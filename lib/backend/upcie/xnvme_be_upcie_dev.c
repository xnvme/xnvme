// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <xnvme_dev.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <xnvme_be_state.h>

static _Atomic int g_ctrlr_count;

/**
 * Address-space width the DMA-address table is sized for
 *
 * One entry per granule over `1 << va_bits`, so the default of 0, meaning
 * uPCIe's 47 bits, reserves 512 MiB with 2 MiB hugepages. That is virtual and
 * demand-paged, but `ulimit -v` refuses it and `vm.overcommit_memory=2` charges
 * it regardless of MAP_NORESERVE. Lowering it narrows what can be registered.
 */
int
xnvme_be_upcie_va_bits(void)
{
	const char *env = getenv("XNVME_UPCIE_VA_BITS");

	return env ? atoi(env) : 0;
}

static uint64_t
_env_u64(const char *name, uint64_t fallback)
{
	const char *env = getenv(name);
	char *end = NULL;
	uint64_t val;

	if (!env || !*env) {
		return fallback;
	}

	val = strtoull(env, &end, 0);
	if (end && *end) {
		XNVME_DEBUG("FAILED: %s('%s') is not a number; using the default", name, env);
		return fallback;
	}

	return val;
}

int
xnvme_be_upcie_iova_range_required(void)
{
	return g_upcie_rte.mode != XNVME_BE_UPCIE_MODE_UIO_LUT;
}

/* The inverse of the kernel's struct iommu_iova_range: what the IOAS may not use */
#define XNVME_BE_UPCIE_IOVA_BASE (256ULL << 30)
#define XNVME_BE_UPCIE_IOVA_SIZE (64ULL << 30)

#define XNVME_BE_UPCIE_HOST_IOVA_BASE (4ULL << 30)

uint64_t
xnvme_be_upcie_host_iova_base(void)
{
	return _env_u64("XNVME_UPCIE_HOST_IOVA_BASE", XNVME_BE_UPCIE_HOST_IOVA_BASE);
}

int
xnvme_be_upcie_host_iova_at_va(void)
{
	const char *env = getenv("XNVME_UPCIE_HOST_IOVA_BASE");

	return !env || !*env;
}

uint64_t
xnvme_be_upcie_iova_base(void)
{
	return _env_u64("XNVME_UPCIE_IOVA_BASE", XNVME_BE_UPCIE_IOVA_BASE);
}

int
xnvme_be_upcie_iova_window_clear(uint64_t iova, uint64_t nbytes)
{
	const uint64_t window = xnvme_be_upcie_iova_base();
	const uint64_t window_size = _env_u64("XNVME_UPCIE_IOVA_SIZE", XNVME_BE_UPCIE_IOVA_SIZE);

	if ((iova < window + window_size) && (iova + nbytes > window)) {
		XNVME_DEBUG("FAILED: 0x%" PRIx64 "+0x%" PRIx64
			    " overlaps the device-memory window",
			    iova, nbytes);
		return -ERANGE;
	}

	return 0;
}

static struct dmamem_iommu_map_pa g_iova_range_imp;
static int g_iova_range_refs;

int
xnvme_be_upcie_iova_range_open(struct xnvme_be_upcie_iova_range *range, const char *bdf)
{
	uint64_t base, size;
	int err;

	if (!range || !bdf) {
		return -EINVAL;
	}

	memset(range, 0, sizeof(*range));

	if (!xnvme_be_upcie_iova_range_required()) {
		return 0;
	}

	if (!UPCIE_HAVE_IOMMU_MAP_PA) {
		XNVME_DEBUG("FAILED: built without the iommu_map_pa UAPI; "
			    "device memory cannot be addressed through an IOMMU");
		return -ENOTSUP;
	}

	if (g_iova_range_refs) {
		range->imp = &g_iova_range_imp;
		range->alive = 1;
		++g_iova_range_refs;

		err = xnvme_be_upcie_iova_range_attach(range, bdf);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_iova_range_attach(%s); err(%d)", bdf,
				    err);
			xnvme_be_upcie_iova_range_close(range);
		}

		return err;
	}

	base = xnvme_be_upcie_iova_base();
	size = _env_u64("XNVME_UPCIE_IOVA_SIZE", XNVME_BE_UPCIE_IOVA_SIZE);

	err = dmamem_iommu_map_pa_open(&g_iova_range_imp, bdf, base, size);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_iommu_map_pa_open(%s); err(%d); "
			    "is the iommu_map_pa module loaded?",
			    bdf, err);
		return err;
	}
	range->imp = &g_iova_range_imp;
	range->alive = 1;
	g_iova_range_refs = 1;

	/* type1 needs none: its heap was placed clear of the range */
	if (g_upcie_rte.aspace.kind != UPCIE_IPC_ASPACE_KIND_IOMMUFD) {
		return 0;
	}

	err = dmamem_iommu_map_pa_reserve_window(range->imp, &g_upcie_rte.aspace.iommufd);
	if (err) {
		XNVME_DEBUG("FAILED: reserving 0x%" PRIx64 "+0x%" PRIx64 "; err(%d)", base, size,
			    err);
		xnvme_be_upcie_iova_range_close(range);
		return err;
	}

	return 0;
}

int
xnvme_be_upcie_iova_range_attach(struct xnvme_be_upcie_iova_range *range, const char *bdf)
{
	int err;

	if (!range || !bdf) {
		return -EINVAL;
	}
	if (!range->alive) {
		return 0;
	}

	err = dmamem_iommu_map_pa_attach(range->imp, bdf);

	return (err == -EEXIST) ? 0 : err;
}

void
xnvme_be_upcie_iova_range_close(struct xnvme_be_upcie_iova_range *range)
{
	if (!range || !range->alive) {
		return;
	}

	if (g_iova_range_refs && !--g_iova_range_refs) {
		dmamem_iommu_map_pa_close(&g_iova_range_imp);
	}
	range->imp = NULL;
	range->alive = 0;
}

/**
 * Terminate the uPCIe runtime-environment
 *
 * The state is globally accessible via g_upcie_rte. What is released is what the flags say is
 * held, so this also takes down what a bring-up that failed part-way took.
 */
static void
_rte_term(void)
{
	xnvme_be_upcie_buf_regs_term();

	xnvme_be_upcie_dmabufs_term(NULL);

	if (g_upcie_rte.connection.alive) {
		/* Closing the connection is what tells the server to take back what this
		 * process still holds. Unless the server is this process's own, nothing
		 * below this is ours to release. */
		xnvme_be_upcie_cplane_disconnect();
		if (!g_upcie_rte.self_served) {
			g_upcie_rte.is_initialized = 0;
			return;
		}
	}
	if (g_upcie_rte.self_served) {
		xnvme_be_upcie_ipc_serve_stop();
		g_upcie_rte.self_served = 0;
	}

	if (g_upcie_rte.mem.heap_alive) {
		dmamem_heap_term(&g_upcie_rte.mem.heap);
		g_upcie_rte.mem.heap_alive = 0;
	}
	g_upcie_rte.mem.dmem = NULL;
	g_upcie_rte.mem.dmem_alive = 0;
	if (g_upcie_rte.aspace_alive) {
		upcie_aspace_close(&g_upcie_rte.aspace);
		g_upcie_rte.aspace_alive = 0;
	}

	g_upcie_rte.mode = XNVME_BE_UPCIE_MODE_UNSET;
	g_upcie_rte.dmabuf_map = XNVME_BE_UPCIE_DMABUF_MAP_AUTO;
	g_upcie_rte.is_initialized = 0;
}

static uint8_t
_aspace_kind(enum xnvme_be_upcie_mode mode)
{
	switch (mode) {
	case XNVME_BE_UPCIE_MODE_VFIO_CDEV:
		return UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	case XNVME_BE_UPCIE_MODE_VFIO_TYPE1:
		return UPCIE_IPC_ASPACE_KIND_TYPE1;
	case XNVME_BE_UPCIE_MODE_UIO_LUT:
		return UPCIE_IPC_ASPACE_KIND_NONE;
	default:
		return 0;
	}
}

/**
 * Open the address space every controller goes into, with heap_size of hugepage memory
 *
 * Behind an IOMMU the memory is at an IOVA equal to its address, so memory mapped later at its
 * own address translates alike. It goes to the host IOVA base instead where attaching a device
 * returns -EADDRINUSE for that address, where it would overlap the device-memory window, or where
 * XNVME_UPCIE_HOST_IOVA_BASE says so. A type1 container maps the memory only when the first
 * device opens.
 */
static int
_rte_init_aspace(enum xnvme_be_upcie_mode mode, size_t heap_size)
{
	struct upcie_aspace_opts opts = {
		.kind = _aspace_kind(mode),
		.iova_where = xnvme_be_upcie_host_iova_at_va() ? UPCIE_ASPACE_IOVA_VA_OR_BASE
							       : UPCIE_ASPACE_IOVA_BASE,
		.iova_base = xnvme_be_upcie_host_iova_base(),
		.va_bits = xnvme_be_upcie_va_bits(),
	};
	const uint8_t kind = opts.kind;
	size_t hugepgsz = 2ULL * 1024 * 1024;
	struct hostmem_config config;
	uint64_t at;
	int err;

	if (!kind) {
		return -EINVAL;
	}
	if (!hostmem_config_init(&config)) {
		hugepgsz = (size_t)config.hugepgsz;
	}
	/* The memory is a multiple of the hugepage size; callers, like xnvmeperf, may ask
	 * for a size that is not */
	heap_size = ((heap_size + hugepgsz - 1) / hugepgsz) * hugepgsz;
	opts.nbytes = heap_size;

	err = upcie_aspace_open(&g_upcie_rte.aspace, &opts);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_aspace_open(kind(%u)); err(%d)%s", kind, err,
			    (kind == UPCIE_IPC_ASPACE_KIND_NONE) ? "; missing CAP_SYS_ADMIN?"
								 : "");
		return err;
	}
	g_upcie_rte.aspace_alive = 1;

	if ((kind == UPCIE_IPC_ASPACE_KIND_NONE) ||
	    (opts.iova_where != UPCIE_ASPACE_IOVA_VA_OR_BASE)) {
		return 0;
	}

	/* A type1 container maps the memory when the first device opens, at its address */
	at = (kind == UPCIE_IPC_ASPACE_KIND_TYPE1)
		     ? (uint64_t)(uintptr_t)g_upcie_rte.aspace.mem.hp.virt
		     : g_upcie_rte.aspace.mem.dmem.base_iova;
	if (!xnvme_be_upcie_iova_window_clear(at, heap_size)) {
		return 0;
	}

	XNVME_DEBUG("INFO: the heap at 0x%" PRIx64 " overlaps the device-memory window; "
		    "mapping it at the host IOVA base",
		    at);
	upcie_aspace_close(&g_upcie_rte.aspace);
	g_upcie_rte.aspace_alive = 0;

	opts.iova_where = UPCIE_ASPACE_IOVA_BASE;
	err = upcie_aspace_open(&g_upcie_rte.aspace, &opts);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_aspace_open(kind(%u), base); err(%d)", kind, err);
		return err;
	}
	g_upcie_rte.aspace_alive = 1;

	return 0;
}

/**
 * Open the device at `uri` in the address space
 *
 * Mapping at any IOVA succeeds in an IOAS with no device attached, so for memory at an address
 * the IOMMU cannot translate, such as one above 2^39 on an IOMMU with 39 address bits, the attach
 * of the first device returns -EADDRINUSE. Nothing is allocated from the memory before
 * then, so the address space is opened again with its memory at the host IOVA base.
 */
static int
_aspace_device_open(struct upcie_device *dev, const char *uri)
{
	struct upcie_aspace_opts opts = {
		.kind = g_upcie_rte.aspace.kind,
		.iova_where = UPCIE_ASPACE_IOVA_BASE,
		.iova_base = xnvme_be_upcie_host_iova_base(),
		.va_bits = xnvme_be_upcie_va_bits(),
		.nbytes = g_upcie_rte.aspace.mem.dmem.size,
	};
	int err;

	err = upcie_aspace_device_open(&g_upcie_rte.aspace, dev, uri);
	if ((err == -EADDRINUSE) && g_upcie_rte.mem.heap_alive &&
	    (g_upcie_rte.aspace.mem.dmem.base_iova ==
	     (uint64_t)g_upcie_rte.aspace.mem.dmem.base_va)) {
		XNVME_DEBUG("INFO: -EADDRINUSE for the heap at its address, and another "
			    "controller uses it there; set XNVME_UPCIE_HOST_IOVA_BASE");
	}
	if ((err != -EADDRINUSE) || g_upcie_rte.mem.heap_alive ||
	    (g_upcie_rte.aspace.kind != UPCIE_IPC_ASPACE_KIND_IOMMUFD) ||
	    (g_upcie_rte.aspace.iova_where != UPCIE_ASPACE_IOVA_VA_OR_BASE)) {
		return err;
	}

	XNVME_DEBUG("INFO: -EADDRINUSE for the heap at its address; "
		    "mapping it at the host IOVA base");
	upcie_aspace_close(&g_upcie_rte.aspace);
	g_upcie_rte.aspace_alive = 0;

	err = upcie_aspace_open(&g_upcie_rte.aspace, &opts);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_aspace_open(kind(%u), base); err(%d)", opts.kind, err);
		return err;
	}
	g_upcie_rte.aspace_alive = 1;

	return upcie_aspace_device_open(&g_upcie_rte.aspace, dev, uri);
}

/**
 * Build the heap on the address space's memory, once a device is open in it
 *
 * A type1 container takes the mapping of that memory only while a device's group is in it.
 */
static int
_rte_heap_init(void)
{
	int err;

	if (g_upcie_rte.mem.heap_alive) {
		return 0;
	}

	/* Placed at the host IOVA base, which may reach into the window */
	if (g_upcie_rte.aspace.kind != UPCIE_IPC_ASPACE_KIND_NONE) {
		err = xnvme_be_upcie_iova_window_clear(g_upcie_rte.aspace.mem.dmem.base_iova,
						       g_upcie_rte.aspace.mem.dmem.size);
		if (err) {
			return err;
		}
	}

	err = dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.aspace.mem.dmem, 4096);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_init(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.dmem = &g_upcie_rte.aspace.mem.dmem;
	g_upcie_rte.mem.dmem_alive = 1;
	g_upcie_rte.mem.heap_alive = 1;

	return 0;
}

/**
 * Bring up the process-wide RTE in the given mode, or verify an already
 * initialized RTE matches. A non-zero opts->homi_id names a runtime another
 * process serves; this connects to it, and fails when nobody answers, since a
 * caller that asked to be served and quietly ran on its own would not know
 * which of the two it measured. The server itself opens without the
 * identifier and serves under it afterwards. Which attachment mode the device
 * is under does not enter into it: what crosses is descriptors, and a
 * descriptor is a descriptor whichever way the controller is reached.
 */
int
xnvme_be_upcie_dmabuf_map_from_opts(enum xnvme_be_upcie_mode mode, const struct xnvme_opts *opts,
				    enum xnvme_be_upcie_dmabuf_map *map)
{
	const char *name = opts->dmabuf_map;

	if (!name[0] || !strcmp(name, "auto")) {
		*map = XNVME_BE_UPCIE_DMABUF_MAP_AUTO;
		return 0;
	}
	if (!strcmp(name, "map_file")) {
		*map = XNVME_BE_UPCIE_DMABUF_MAP_FILE;
	} else if (!strcmp(name, "map_pa")) {
		if (!UPCIE_HAVE_DMABUF_IMPORT) {
			XNVME_DEBUG("FAILED: dmabuf_map('map_pa'); built without "
				    "<linux/dmabuf_import.h>");
			return -ENOTSUP;
		}
		if (!UPCIE_HAVE_IOMMU_MAP_PA) {
			XNVME_DEBUG("FAILED: dmabuf_map('map_pa'); built without "
				    "<linux/iommu_map_pa.h>");
			return -ENOTSUP;
		}
		*map = XNVME_BE_UPCIE_DMABUF_MAP_PA;
	} else {
		XNVME_DEBUG("FAILED: dmabuf_map('%s') is not 'auto', 'map_file' or 'map_pa'",
			    name);
		return -EINVAL;
	}
	if (mode != XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		XNVME_DEBUG("FAILED: dmabuf_map('%s') needs a controller behind an iommufd", name);
		return -EINVAL;
	}

	return 0;
}

static int
_rte_init(enum xnvme_be_upcie_mode mode, struct xnvme_opts *opts, const char *bdf)
{
	enum xnvme_be_upcie_dmabuf_map dmabuf_map = XNVME_BE_UPCIE_DMABUF_MAP_AUTO;
	size_t heap_size = opts->host_heap_size;
	int err;

	if (!opts->homi_id) {
		err = xnvme_be_upcie_dmabuf_map_from_opts(mode, opts, &dmabuf_map);
		if (err) {
			return err;
		}
	}

	if (g_upcie_rte.is_initialized) {
		if (g_upcie_rte.mode != mode) {
			XNVME_DEBUG("FAILED: existing upcie RTE mode(%d) != requested(%d)",
				    g_upcie_rte.mode, mode);
			return -EINVAL;
		}
		if (!opts->homi_id && (g_upcie_rte.dmabuf_map != dmabuf_map)) {
			XNVME_DEBUG("FAILED: existing upcie RTE dmabuf_map(%d) != requested(%d)",
				    g_upcie_rte.dmabuf_map, dmabuf_map);
			return -EINVAL;
		}
		return 0;
	}

	if (!heap_size) {
		heap_size = XNVME_BE_UPCIE_DEFAULT_HEAP_SIZE;
	}

	g_upcie_rte.mode = mode;

	if (opts->homi_id) {
		err = xnvme_be_upcie_cplane_init_connection(opts->homi_id, bdf, NULL);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_init_connection(%u); err(%d)",
				    opts->homi_id, err);
			g_upcie_rte.mode = XNVME_BE_UPCIE_MODE_UNSET;
			return err;
		}
		g_upcie_rte.is_initialized = 1;

		return 0;
	}

	err = _rte_init_aspace(mode, heap_size);
	if (err) {
		_rte_term();
		return err;
	}
	g_upcie_rte.self_served = !opts->homi_owner;
	g_upcie_rte.dmabuf_map = dmabuf_map;

	g_upcie_rte.is_initialized = 1;
	return 0;
}

/**
 * Close a controller and the device under it
 *
 * Shared by the create-qpair failure path and by ctrlr_term, so the two
 * cannot drift apart.
 */
static void
_ctrlr_close(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	/* The server closed it with its device */
	if (ctrlr->ctrl->removed) {
		return;
	}
	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	nvme_controller_close(ctrlr->ctrl, &g_upcie_rte.mem.heap);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	upcie_aspace_device_close(&g_upcie_rte.aspace, &ctrlr->ctrl->dev);
}

/**
 * Open the controller at `uri` as its owner and serve it to this process, in `ctrlr->owned`
 *
 * The first controller brings up the heap and the server; the process then reaches every
 * controller as a client of that server, through the same requests as a client of HOMI.
 */
static int
_owned_open(struct xnvme_be_upcie_ctrlr *ctrlr, const char *uri)
{
	struct nvme_controller *own;
	int index, err;

	own = calloc(1, sizeof(*own));
	if (!own) {
		return -ENOMEM;
	}

	err = _aspace_device_open(&own->dev, uri);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_aspace_device_open(%s); err(%d)", uri, err);
		free(own);
		return err;
	}

	err = _rte_heap_init();
	if (!err) {
		pthread_mutex_lock(&g_upcie_rte.mem.lock);
		err = nvme_controller_open(own, &g_upcie_rte.mem.heap);
		pthread_mutex_unlock(&g_upcie_rte.mem.lock);
		if (err) {
			XNVME_DEBUG("FAILED: nvme_controller_open(%s); err(%d)", uri, err);
		}
	}
	if (err) {
		upcie_aspace_device_close(&g_upcie_rte.aspace, &own->dev);
		free(own);
		return err;
	}

	err = xnvme_be_upcie_ipc_serve_local_start();
	index = ((err == 0) || (err == -EBUSY)) ? xnvme_be_upcie_ipc_serve_ctrlr_add(own, uri)
						: err;
	if (index < 0) {
		XNVME_DEBUG("FAILED: serving %s to this process; err(%d)", uri, index);
		pthread_mutex_lock(&g_upcie_rte.mem.lock);
		nvme_controller_close(own, &g_upcie_rte.mem.heap);
		pthread_mutex_unlock(&g_upcie_rte.mem.lock);
		upcie_aspace_device_close(&g_upcie_rte.aspace, &own->dev);
		free(own);
		return index;
	}

	ctrlr->owned = own;
	ctrlr->owned_index = (uint32_t)index;

	return 0;
}

/*
 * Shut the controller down and stop serving it; kept open where a client still holds queue
 * pairs on it, which only a client that failed to detach does
 */
static void
_owned_close(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct nvme_controller *own = ctrlr->owned;
	int err;

	if (!own) {
		return;
	}

	err = xnvme_be_upcie_ipc_serve_ctrlr_remove(ctrlr->owned_index);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_ipc_serve_ctrlr_remove(%u); err(%d)",
			    ctrlr->owned_index, err);
		return;
	}
	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	nvme_controller_close(own, &g_upcie_rte.mem.heap);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	upcie_aspace_device_close(&g_upcie_rte.aspace, &own->dev);
	free(own);
	ctrlr->owned = NULL;
}

/**
 * Initialize the uPCIe controller.
 *
 * Initializes the runtime environment, allocates a shared xnvme_be_upcie_ctrlr,
 * opens the NVMe controller and creates a sync qpair. The returned handle is
 * stored in cref and written to the ctrlr member of its state by the platform.
 */
void *
xnvme_be_upcie_ctrlr_init(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_ctrlr *ctrlr = NULL;
	char driver_name[sizeof(dev->ident.kernel_driver)] = {0};
	enum xnvme_be_upcie_mode mode = XNVME_BE_UPCIE_MODE_UNSET;
	char cdev_path[PATH_MAX] = {0};
	int err;

	err = xnvme_be_upcie_get_driver_name(dev->ident.uri, driver_name, sizeof(driver_name));
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_get_driver_name(%s); err(%d)", dev->ident.uri,
			    err);
		errno = -err;
		return NULL;
	}
	snprintf(dev->ident.kernel_driver, sizeof(dev->ident.kernel_driver), "%s", driver_name);

	err = xnvme_be_upcie_mode_from_driver(dev->ident.uri, driver_name, &mode, cdev_path,
					      sizeof(cdev_path));
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_mode_from_driver(%s); err(%d)", driver_name,
			    err);
		errno = -err;
		return NULL;
	}

	err = _rte_init(mode, &dev->opts, dev->ident.uri);
	if (err) {
		XNVME_DEBUG("FAILED: _rte_init(mode(%d))", mode);
		errno = -err;
		return NULL;
	}

	ctrlr = calloc(1, sizeof(*ctrlr));
	if (!ctrlr) {
		XNVME_DEBUG("FAILED: calloc(ctrlr)");
		errno = ENOMEM;
		goto failed;
	}

	if (g_upcie_rte.self_served) {
		err = _owned_open(ctrlr, dev->ident.uri);
		if (err) {
			errno = -err;
			goto failed;
		}
	}

	/* Connected: the controller is open in another process, or served by this one, so this
	 * builds a description of it and asks the server for a queue to submit on. */
	if (g_upcie_rte.connection.alive || g_upcie_rte.self_served) {
		ctrlr->ctrl = calloc(1, sizeof(*ctrlr->ctrl));
		if (!ctrlr->ctrl) {
			XNVME_DEBUG("FAILED: calloc(ctrl)");
			errno = ENOMEM;
			goto failed;
		}

		err = xnvme_be_upcie_cplane_init_connection(dev->opts.homi_id, dev->ident.uri,
							    ctrlr);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_init_connection(%s); err(%d)",
				    dev->ident.uri, err);
			errno = -err;
			goto failed;
		}

		err = xnvme_be_upcie_cplane_ctrlr_from_base(ctrlr);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_ctrlr_from_base(); err(%d)",
				    err);
			errno = -err;
			goto failed;
		}

		/* No I/O queue yet: one is dedicated to whoever holds it, so it
		 * is asked for on first use rather than at open. */

		g_ctrlr_count++;

		return ctrlr;
	}

	ctrlr->ctrl = calloc(1, sizeof(*ctrlr->ctrl));
	if (!ctrlr->ctrl) {
		XNVME_DEBUG("FAILED: calloc(ctrl)");
		errno = ENOMEM;
		goto failed;
	}

	err = _aspace_device_open(&ctrlr->ctrl->dev, dev->ident.uri);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_aspace_device_open(%s); err(%d)", dev->ident.uri, err);
		errno = -err;
		goto failed;
	}

	err = _rte_heap_init();
	if (!err) {
		/* Opened before the controller is served, so the admin commands of the open
		 * hold up only this process's own allocations */
		pthread_mutex_lock(&g_upcie_rte.mem.lock);
		err = nvme_controller_open(ctrlr->ctrl, &g_upcie_rte.mem.heap);
		pthread_mutex_unlock(&g_upcie_rte.mem.lock);
		if (err) {
			XNVME_DEBUG("FAILED: nvme_controller_open(%s); err(%d)", dev->ident.uri,
				    err);
		}
	}
	if (err) {
		upcie_aspace_device_close(&g_upcie_rte.aspace, &ctrlr->ctrl->dev);
		errno = -err;
		goto failed;
	}

	err = xnvme_be_upcie_qpair_create(ctrlr->ctrl, &ctrlr->sync, 16, &ctrlr->sync_offsets.sq,
					  &ctrlr->sync_offsets.cq, &ctrlr->sync_offsets.prp, 0, 0);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_qpair_create(%d)", err);
		errno = -err;
		_ctrlr_close(ctrlr);
		goto failed;
	}

	g_ctrlr_count++;

	return ctrlr;

failed:
	if (ctrlr) {
		/* Only the served path maps BAR0 into ctrlr; a direct open maps it in ctrl */
		if (ctrlr->bar0) {
			munmap(ctrlr->bar0, ctrlr->bar0_nbytes);
		}
		if (ctrlr->attached) {
			xnvme_be_upcie_ipc_client_detach(ctrlr);
		}
		_owned_close(ctrlr);
		free(ctrlr->ctrl);
		free(ctrlr);
	}

	if (g_ctrlr_count == 0) {
		_rte_term();
	}

	return NULL;
}

int
xnvme_be_upcie_ctrlr_term(void *handle)
{
	struct xnvme_be_upcie_ctrlr *ctrlr = handle;

	xnvme_be_upcie_dmabufs_term(ctrlr);

	if (g_upcie_rte.connection.alive) {
		/* Hand the I/O queue back, if one was ever asked for, and let go
		 * of the description and of the BAR0 mapping made for it. The
		 * controller itself is the server's and is not closed here. */
		xnvme_be_upcie_ctrlr_admin_prp_release(ctrlr);
		xnvme_be_upcie_cplane_free_qpair(ctrlr, &ctrlr->sync);
		if (ctrlr->bar0) {
			munmap(ctrlr->bar0, ctrlr->bar0_nbytes);
		}
		xnvme_be_upcie_ipc_client_detach(ctrlr);
		/* The connection is not closed here: it is the process's rather
		 * than this controller's, so it goes with the runtime, which
		 * _rte_term() takes down when the last controller closes. */
		_owned_close(ctrlr);
		free(ctrlr->ctrl);
		free(ctrlr);

		if (--g_ctrlr_count == 0) {
			_rte_term();
		}

		return 0;
	}

	xnvme_be_upcie_qpair_delete(ctrlr->ctrl, &ctrlr->sync, ctrlr->sync_offsets.sq,
				    ctrlr->sync_offsets.cq, ctrlr->sync_offsets.prp);
	_ctrlr_close(ctrlr);
	free(ctrlr->ctrl);
	free(ctrlr);

	if (--g_ctrlr_count == 0) {
		_rte_term();
	}

	return 0;
}

void
xnvme_be_upcie_dev_close(struct xnvme_dev *XNVME_UNUSED(dev))
{
}

int
xnvme_be_upcie_dev_open(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	dev->ident.dtype =
		dev->opts.nsid ? XNVME_DEV_TYPE_NVME_NAMESPACE : XNVME_DEV_TYPE_NVME_CONTROLLER;
	dev->ident.csi = XNVME_SPEC_BASE_CSI_NVM_COMMAND_SET;
	dev->ident.nsid = dev->opts.nsid;

	/* Data buffers come off the host heap; the GPU backends override this with
	 * their device heap once their runtime is up. */
	state->dmem = g_upcie_rte.mem.dmem;

	return 0;
}

int
xnvme_be_upcie_qpair_create(struct nvme_controller *ctrl, struct nvme_qpair *qp, uint16_t depth,
			    size_t *sq_offset, size_t *cq_offset, size_t *prp_offset,
			    uint64_t sq_iova, uint64_t cq_iova)
{
	uint64_t sq_heap_iova = 0, cq_heap_iova = 0;
	int err;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = nvme_controller_io_qpair_alloc(ctrl, qp, depth, &g_upcie_rte.mem.heap, sq_offset,
					     cq_offset, prp_offset, &sq_heap_iova, &cq_heap_iova);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_io_qpair_alloc(); err(%d)", err);
		/* nvme_qpair_init() sets the qid it was given; it is free again, and no create
		 * was sent */
		memset(qp, 0, sizeof(*qp));
		return err;
	}

	err = nvme_controller_io_qpair_create_cmds(ctrl, qp, sq_iova ? sq_iova : sq_heap_iova,
						   cq_iova ? cq_iova : cq_heap_iova);
	if (err && (err != -EIO)) {
		/* The controller may still reach the queues */
		XNVME_DEBUG("FAILED: create(qid=%u); err(%d), keeping its memory and its id",
			    qp->qid, err);
		return err;
	}
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_io_qpair_create_cmds(); err(%d)", err);
		pthread_mutex_lock(&g_upcie_rte.mem.lock);
		nvme_controller_io_qpair_free(ctrl, qp, &g_upcie_rte.mem.heap, *sq_offset,
					      *cq_offset, *prp_offset);
		pthread_mutex_unlock(&g_upcie_rte.mem.lock);
		return err;
	}

	return 0;
}

int
xnvme_be_upcie_qpair_delete(struct nvme_controller *ctrl, struct nvme_qpair *qp, size_t sq_offset,
			    size_t cq_offset, size_t prp_offset)
{
	int err;

	/* A removed controller has no queues left to delete */
	err = ctrl->removed ? 0 : nvme_controller_io_qpair_delete_cmds(ctrl, qp);
	if (err) {
		XNVME_DEBUG("FAILED: delete(qid=%u); err(%d), keeping its memory and its id",
			    qp->qid, err);
		return err;
	}

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	nvme_controller_io_qpair_free(ctrl, qp, &g_upcie_rte.mem.heap, sq_offset, cq_offset,
				      prp_offset);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return 0;
}

int
xnvme_be_upcie_ctrlr_qpair_create_at(struct xnvme_dev *dev, uint64_t sq_addr, uint64_t cq_addr,
				     uint16_t depth, uint32_t *qid)
{
	struct xnvme_be_upcie_state *state;
	struct nvme_controller *ctrl;
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	uint16_t allocated;
	int err;

	if (!dev || !qid || !depth || !sq_addr || !cq_addr) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = nvme_controller_qid_alloc(ctrl);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	if (err < 0) {
		XNVME_DEBUG("FAILED: nvme_controller_qid_alloc(); err(%d)", err);
		return -EBUSY;
	}
	allocated = (uint16_t)err;

	/* CQ first: the SQ create names it */
	cmd.opc = 0x5; ///< Create I/O Completion Queue
	cmd.prp1 = cq_addr;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | allocated;
	cmd.cdw11 = 0x1; ///< Physically contiguous
	err = nvme_qpair_submit_sync(&ctrl->aq, &cmd, ctrl->base.admin_timeout_ms, &cpl);
	if (err || (cpl.status & 0xFFFE)) {
		/* A refused create completes with a status rather than failing */
		XNVME_DEBUG("FAILED: Create I/O CQ; err(%d) status(0x%x)", err,
			    cpl.status & 0xFFFE);
		pthread_mutex_lock(&g_upcie_rte.mem.lock);
		nvme_qid_free(ctrl->qids, allocated);
		pthread_mutex_unlock(&g_upcie_rte.mem.lock);
		return err ? err : -EIO;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&cpl, 0, sizeof(cpl));
	cmd.opc = 0x1; ///< Create I/O Submission Queue
	cmd.prp1 = sq_addr;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | allocated;
	cmd.cdw11 = ((uint32_t)allocated << 16) | 0x1;
	err = nvme_qpair_submit_sync(&ctrl->aq, &cmd, ctrl->base.admin_timeout_ms, &cpl);
	if (err || (cpl.status & 0xFFFE)) {
		XNVME_DEBUG("FAILED: Create I/O SQ; err(%d) status(0x%x)", err,
			    cpl.status & 0xFFFE);
		xnvme_be_upcie_ctrlr_qpair_delete_id(dev, allocated);
		return err ? err : -EIO;
	}

	*qid = allocated;

	return 0;
}

int
xnvme_be_upcie_ctrlr_qpair_delete_id(struct xnvme_dev *dev, uint32_t qid)
{
	struct xnvme_be_upcie_state *state;
	struct nvme_controller *ctrl;
	int err, first;

	if (!dev || !qid) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;

	if (g_upcie_rte.connection.alive) {
		return xnvme_be_upcie_cplane_free_qpair_at(state->ctrlr, qid);
	}

	{
		struct nvme_command cmd = {0};
		struct nvme_completion cpl = {0};

		cmd.opc = 0x0; ///< Delete I/O Submission Queue
		cmd.cdw10 = qid;
		first = nvme_qpair_submit_sync(&ctrl->aq, &cmd, ctrl->base.admin_timeout_ms, &cpl);
		if (first) {
			XNVME_DEBUG("FAILED: Delete I/O SQ(%u); err(%d)", qid, first);
		}
	}
	{
		struct nvme_command cmd = {0};
		struct nvme_completion cpl = {0};

		cmd.opc = 0x4; ///< Delete I/O Completion Queue
		cmd.cdw10 = qid;
		err = nvme_qpair_submit_sync(&ctrl->aq, &cmd, ctrl->base.admin_timeout_ms, &cpl);
		if (err) {
			XNVME_DEBUG("FAILED: Delete I/O CQ(%u); err(%d)", qid, err);
		}
	}

	/* The identifier goes back regardless; the client is gone either way */
	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	nvme_qid_free(ctrl->qids, (uint16_t)qid);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return first ? first : err;
}

/* The events reach a client of a server; the server's own process has no connection to them */
int
xnvme_be_upcie_dev_event_fd(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	if (!state->ctrlr || !state->ctrlr->attached) {
		return -ENOTSUP;
	}

	return xnvme_be_upcie_ipc_client_event_fd((uint32_t)state->ctrlr->index);
}

int
xnvme_be_upcie_dev_event_get(struct xnvme_dev *dev, struct xnvme_dev_event *event)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	if (!state->ctrlr || !state->ctrlr->attached) {
		return -ENOTSUP;
	}

	return xnvme_be_upcie_ipc_client_event_get((uint32_t)state->ctrlr->index, event);
}

#endif

struct xnvme_be_dev g_xnvme_be_upcie_dev = {
#ifdef XNVME_BE_UPCIE_ENABLED
	.dev_open = xnvme_be_upcie_dev_open,
	.dev_close = xnvme_be_upcie_dev_close,
	.id = "upcie",
	.ctrlr_init = xnvme_be_upcie_ctrlr_init,
	.ctrlr_term = xnvme_be_upcie_ctrlr_term,
	.event_fd = xnvme_be_upcie_dev_event_fd,
	.event_get = xnvme_be_upcie_dev_event_get,
#else
	.dev_open = xnvme_be_nosys_dev_open,
	.dev_close = xnvme_be_nosys_dev_close,
	.id = "nosys",
	.ctrlr_init = NULL,
	.ctrlr_term = NULL,
#endif
};
