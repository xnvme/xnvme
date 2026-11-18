// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <limits.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <xnvme_dev.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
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

#ifdef UPCIE_HAVE_IOMMUFD
static int
_dmamem_from_memfd_at_host_base(struct dmamem *dmem, struct iommufd *iommufd, size_t heap_size,
				size_t hugepgsz)
{
	struct iommu_ioas_allow_iovas all = {0};
	struct iommu_iova_range above = {0};
	int err;

	above.start = xnvme_be_upcie_host_iova_base();
	above.last = xnvme_be_upcie_iova_base() - 1;
	if (above.last < above.start) {
		XNVME_DEBUG("FAILED: host IOVA base(0x%" PRIx64 ") is not below the "
			    "device-memory window",
			    (uint64_t)above.start);
		return -ERANGE;
	}

	err = iommufd_ioas_allow_iovas(iommufd, &above, 1);
	if (err) {
		XNVME_DEBUG("FAILED: iommufd_ioas_allow_iovas(0x%" PRIx64 "); err(%d)",
			    (uint64_t)above.start, err);
		return err;
	}

	err = dmamem_from_memfd(dmem, iommufd, heap_size, hugepgsz);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_from_memfd(); err(%d); does the heap fit "
			    "0x%" PRIx64 "..0x%" PRIx64 "?",
			    err, (uint64_t)above.start, (uint64_t)above.last);
	}

	all.size = sizeof(all);
	all.ioas_id = iommufd->ioas_id;
	if (ioctl(iommufd->fd, IOMMU_IOAS_ALLOW_IOVAS, &all) == -1) {
		int cleared = -errno;

		XNVME_DEBUG("FAILED: ioctl(IOMMU_IOAS_ALLOW_IOVAS, none); err(%d)", cleared);
		if (!err) {
			dmamem_destroy(dmem);
			err = cleared;
		}
	}

	return err;
}
#else
static int
_dmamem_from_memfd_at_host_base(struct dmamem *XNVME_UNUSED(dmem),
				struct iommufd *XNVME_UNUSED(iommufd),
				size_t XNVME_UNUSED(heap_size), size_t XNVME_UNUSED(hugepgsz))
{
	XNVME_DEBUG("FAILED: not supported, built on system without IOMMUFD");
	return -ENOTSUP;
}
#endif

/**
 * At an IOVA equal to its address, so memory mapped later at its own address translates alike
 *
 * Where the IOMMU cannot hold that address, or XNVME_UPCIE_HOST_IOVA_BASE says otherwise, at the
 * host IOVA base, and then nothing can be registered. Mapping at any address succeeds in an IOAS
 * with no device attached, so for an address the IOMMU cannot hold, the attach of the first
 * controller fails; see _rte_vfio_cdev_heap_to_host_base().
 */
static int
_dmamem_from_memfd_heap(struct dmamem *dmem, struct iommufd *iommufd, size_t heap_size,
			size_t hugepgsz)
{
	int err;

	if (xnvme_be_upcie_host_iova_at_va()) {
		err = dmamem_from_memfd_at_va(dmem, iommufd, heap_size, hugepgsz);
		if (!err) {
			err = xnvme_be_upcie_iova_window_clear(dmem->base_iova, dmem->size);
			if (!err) {
				return 0;
			}
			dmamem_destroy(dmem);
		}
		XNVME_DEBUG("INFO: the heap cannot sit at its address; err(%d); "
			    "mapping it at the host IOVA base",
			    err);
	}

	return _dmamem_from_memfd_at_host_base(dmem, iommufd, heap_size, hugepgsz);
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

	/* type1 needs none: its hugepage is mapped at the host base, below the range */
	if (g_upcie_rte.mode != XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		return 0;
	}

	err = dmamem_iommu_map_pa_reserve_window(range->imp, &g_upcie_rte.cdev.iommufd);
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
		/* Nothing below this is ours to release: the memory belongs to
		 * whoever is serving, and closing the socket is what tells it
		 * to take back what this process still holds. */
		xnvme_be_upcie_cplane_disconnect();
		g_upcie_rte.is_initialized = 0;
		return;
	}

	if (g_upcie_rte.mem.heap_alive) {
		dmamem_heap_term(&g_upcie_rte.mem.heap);
		g_upcie_rte.mem.heap_alive = 0;
	}
	if (g_upcie_rte.mem.dmem_alive) {
		dmamem_destroy(&g_upcie_rte.mem.dmem);
		g_upcie_rte.mem.dmem_alive = 0;
	}
	if (g_upcie_rte.mem.hp_alive) {
		hostmem_hugepage_free(&g_upcie_rte.mem.hp);
		g_upcie_rte.mem.hp_alive = 0;
	}
	if (g_upcie_rte.type1.container_alive) {
		vfio_container_close(&g_upcie_rte.type1.container);
		g_upcie_rte.type1.container_alive = 0;
		g_upcie_rte.type1.iommu_set = 0;
	}
	if (g_upcie_rte.cdev.ioas_alive) {
		iommufd_destroy(&g_upcie_rte.cdev.iommufd, g_upcie_rte.cdev.iommufd.ioas_id);
		g_upcie_rte.cdev.ioas_alive = 0;
	}
	if (g_upcie_rte.cdev.iommufd_alive) {
		iommufd_close(&g_upcie_rte.cdev.iommufd);
		g_upcie_rte.cdev.iommufd_alive = 0;
	}

	g_upcie_rte.mode = XNVME_BE_UPCIE_MODE_UNSET;
	g_upcie_rte.is_initialized = 0;
}

/**
 * Bring up the RTE in VFIO_CDEV mode.
 *
 * /dev/iommu + one IOAS + a hugepage-backed memfd imported via
 * IOMMU_IOAS_MAP_FILE at an IOVA equal to its address, or at the host IOVA
 * base; see _dmamem_from_memfd_heap(). All controllers opened afterwards
 * attach into this same IOAS so their PRPs translate arithmetically, as does
 * memory registered later with xnvme_buf_register().
 */
static int
_rte_init_vfio_cdev(size_t heap_size)
{
	size_t hugepgsz = 2ULL * 1024 * 1024;
	int err;

	/* dmamem_from_memfd requires size to be a multiple of hugepgsz;
	 * round up so callers (like xnvmeperf) that hand us a page-off
	 * size don't fail at -EINVAL. */
	heap_size = ((heap_size + hugepgsz - 1) / hugepgsz) * hugepgsz;

	err = iommufd_open(&g_upcie_rte.cdev.iommufd);
	if (err) {
		XNVME_DEBUG("FAILED: iommufd_open(); err(%d)", err);
		return err;
	}
	g_upcie_rte.cdev.iommufd_alive = 1;

	err = iommufd_ioas_alloc(&g_upcie_rte.cdev.iommufd);
	if (err) {
		XNVME_DEBUG("FAILED: iommufd_ioas_alloc(); err(%d)", err);
		return err;
	}
	g_upcie_rte.cdev.ioas_alive = 1;

	err = _dmamem_from_memfd_heap(&g_upcie_rte.mem.dmem, &g_upcie_rte.cdev.iommufd, heap_size,
				      hugepgsz);
	if (err) {
		XNVME_DEBUG("FAILED: _dmamem_from_memfd_heap(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.dmem_alive = 1;

	err = dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.mem.dmem, 4096);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_init(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.heap_alive = 1;

	return 0;
}

/**
 * Move the heap of VFIO_CDEV mode from its address to the host IOVA base
 *
 * Mapping at any IOVA succeeds in an IOAS with no device attached, so for a heap at an address the
 * IOMMU cannot translate, such as one above 2^39 on an IOMMU with 39 address bits, the attach of
 * the first controller returns -EADDRINUSE. Nothing is allocated from the heap until a
 * controller is open, so the heap is mapped again at the host IOVA base.
 */
static int
_rte_vfio_cdev_heap_to_host_base(void)
{
	const size_t heap_size = g_upcie_rte.mem.dmem.size;
	int err;

	dmamem_heap_term(&g_upcie_rte.mem.heap);
	g_upcie_rte.mem.heap_alive = 0;
	dmamem_destroy(&g_upcie_rte.mem.dmem);
	g_upcie_rte.mem.dmem_alive = 0;

	err = _dmamem_from_memfd_at_host_base(&g_upcie_rte.mem.dmem, &g_upcie_rte.cdev.iommufd,
					      heap_size, 2ULL * 1024 * 1024);
	if (err) {
		XNVME_DEBUG("FAILED: _dmamem_from_memfd_at_host_base(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.dmem_alive = 1;

	err = dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.mem.dmem, 4096);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_init(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.heap_alive = 1;

	return 0;
}

/**
 * Bring up the RTE in UIO_LUT mode.
 *
 * Allocate a hostmem_hugepage (with phys_lut populated via pagemap) and
 * wrap it via dmamem_from_hostmem_lut so translation returns physical
 * addresses. Requires CAP_SYS_ADMIN so the pagemap read at
 * hostmem_hugepage_alloc time succeeds; without it dmamem_from_hostmem_lut
 * fails with EINVAL and the RTE bring-up aborts.
 */
static int
_rte_init_uio_lut(size_t heap_size)
{
	int err;

	err = hostmem_config_init(&g_upcie_rte.mem.config);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_config_init(); err(%d)", err);
		return err;
	}
	heap_size = ((heap_size + g_upcie_rte.mem.config.hugepgsz - 1) /
		     g_upcie_rte.mem.config.hugepgsz) *
		    g_upcie_rte.mem.config.hugepgsz;

	err = hostmem_hugepage_alloc(heap_size, &g_upcie_rte.mem.hp, &g_upcie_rte.mem.config);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_hugepage_alloc(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.hp_alive = 1;

	err = dmamem_from_hostmem_registry(&g_upcie_rte.mem.dmem, &g_upcie_rte.mem.hp,
					   xnvme_be_upcie_va_bits());
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_from_hostmem_registry(); err(%d) "
			    "(missing CAP_SYS_ADMIN?)",
			    err);
		return err;
	}
	g_upcie_rte.mem.dmem_alive = 1;

	err = dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.mem.dmem, 4096);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_init(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.heap_alive = 1;

	return 0;
}

/**
 * Bring up the RTE in VFIO_TYPE1 mode.
 *
 * Opens a vfio type1 container and allocates the hostmem_hugepage that
 * backs the shared dmamem_heap. The container is not yet iommu-set nor
 * mapped; that happens on the first ctrlr_init when a group first gets
 * attached (VFIO_SET_IOMMU requires a group attached to the container
 * before it can be set, so the mapping has to wait). Subsequent
 * ctrlr_init calls skip the iommu-set + MAP_DMA and just attach their
 * group + acquire BAR0.
 */
static int
_rte_init_vfio_type1(size_t heap_size)
{
	int err;

	err = hostmem_config_init(&g_upcie_rte.mem.config);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_config_init(); err(%d)", err);
		return err;
	}
	heap_size = ((heap_size + g_upcie_rte.mem.config.hugepgsz - 1) /
		     g_upcie_rte.mem.config.hugepgsz) *
		    g_upcie_rte.mem.config.hugepgsz;

	err = hostmem_hugepage_alloc(heap_size, &g_upcie_rte.mem.hp, &g_upcie_rte.mem.config);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_hugepage_alloc(); err(%d)", err);
		return err;
	}
	g_upcie_rte.mem.hp_alive = 1;

	err = vfio_container_open(&g_upcie_rte.type1.container);
	if (err) {
		XNVME_DEBUG("FAILED: vfio_container_open(); err(%d)", err);
		return err;
	}
	g_upcie_rte.type1.container_alive = 1;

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
static int
_rte_init(enum xnvme_be_upcie_mode mode, struct xnvme_opts *opts, const char *bdf)
{
	size_t heap_size = opts->host_heap_size;
	int err;

	if (g_upcie_rte.is_initialized) {
		if (g_upcie_rte.mode != mode) {
			XNVME_DEBUG("FAILED: existing upcie RTE mode(%d) != requested(%d)",
				    g_upcie_rte.mode, mode);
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

	switch (mode) {
	case XNVME_BE_UPCIE_MODE_VFIO_CDEV:
		err = _rte_init_vfio_cdev(heap_size);
		break;
	case XNVME_BE_UPCIE_MODE_UIO_LUT:
		err = _rte_init_uio_lut(heap_size);
		break;
	case XNVME_BE_UPCIE_MODE_VFIO_TYPE1:
		err = _rte_init_vfio_type1(heap_size);
		break;
	default:
		err = -EINVAL;
		break;
	}

	if (err) {
		_rte_term();
		return err;
	}

	g_upcie_rte.is_initialized = 1;
	return 0;
}

/**
 * Enable PCI Bus Master for the given BDF
 *
 * Reads the PCI Command register via sysfs config space and sets the Bus Master Enable bit,
 * unless it is already set, then it exits early.
 *
 * @param bdf PCI Bus-Device-Function string, e.g. "0000:01:00.0"
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 */
static int
_pci_enable_bus_master(const char *bdf)
{
	char path[256] = {0};
	uint16_t cmd = 0;
	int fd;
	ssize_t ret;

	if (snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", bdf) >=
	    (int)sizeof(path)) {
		XNVME_DEBUG("FAILED: bdf(%s) does not fit", bdf);
		return -ENAMETOOLONG;
	}

	fd = open(path, O_RDWR);
	if (fd < 0) {
		XNVME_DEBUG("FAILED: open(%s); errno(%d)", path, errno);
		return -errno;
	}

	ret = pread(fd, &cmd, sizeof(cmd), 0x04);
	if (ret != sizeof(cmd)) {
		XNVME_DEBUG("FAILED: pread(PCI_COMMAND); ret(%zd)", ret);
		close(fd);
		return -EIO;
	}

	if (cmd & 0x4) {
		close(fd);
		return 0;
	}

	cmd |= 0x4;

	ret = pwrite(fd, &cmd, sizeof(cmd), 0x04);
	if (ret != sizeof(cmd)) {
		XNVME_DEBUG("FAILED: pwrite(PCI_COMMAND); ret(%zd)", ret);
		close(fd);
		return -EIO;
	}

	close(fd);
	return 0;
}

/**
 * Close a controller the way it was opened, and detach its type1 group.
 *
 * Shared by the create-qpair failure path and by ctrlr_term, so the two
 * cannot drift apart.
 */
static void
_ctrlr_close(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	switch (g_upcie_rte.mode) {
	case XNVME_BE_UPCIE_MODE_VFIO_CDEV:
		nvme_controller_close_dmamem_vfio(ctrlr->ctrl, &ctrlr->attach.vfio,
						  &g_upcie_rte.mem.heap);
		break;
	case XNVME_BE_UPCIE_MODE_UIO_LUT:
		nvme_controller_close_dmamem_uio(ctrlr->ctrl, &ctrlr->attach.uio,
						 &g_upcie_rte.mem.heap);
		break;
	case XNVME_BE_UPCIE_MODE_VFIO_TYPE1:
		nvme_controller_close_dmamem_type1(ctrlr->ctrl, &ctrlr->attach.type1,
						   &g_upcie_rte.mem.heap);
		if (ctrlr->attach.type1_group_attached) {
			vfio_group_close(&ctrlr->attach.type1_group);
			ctrlr->attach.type1_group_attached = 0;
		}
		break;
	default:
		break;
	}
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

	/* Only the server writes the PCI Command register; the server already flipped
	 * Bus Master Enable at open time and a client neither needs to nor typically
	 * may touch config space. */
	if (!g_upcie_rte.connection.alive) {
		err = _pci_enable_bus_master(dev->ident.uri);
		if (err) {
			XNVME_DEBUG("FAILED: _pci_enable_bus_master(%s)", dev->ident.uri);
			errno = -err;
			goto failed;
		}
	}

	ctrlr = calloc(1, sizeof(*ctrlr));
	if (!ctrlr) {
		XNVME_DEBUG("FAILED: calloc(ctrlr)");
		errno = ENOMEM;
		goto failed;
	}

	ctrlr->attach.type1_group.fd = -1;

	/* Connected: the controller is open in another process, so this builds a
	 * description of it and asks that process for a queue to submit on. */
	if (g_upcie_rte.connection.alive) {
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

	switch (g_upcie_rte.mode) {
	case XNVME_BE_UPCIE_MODE_VFIO_CDEV:
		err = nvme_controller_open_dmamem_vfio(ctrlr->ctrl, &ctrlr->attach.vfio,
						       &g_upcie_rte.cdev.iommufd,
						       &g_upcie_rte.mem.heap, cdev_path);
		if ((err == -EADDRINUSE) && !g_ctrlr_count &&
		    (g_upcie_rte.mem.dmem.base_iova == (uint64_t)g_upcie_rte.mem.dmem.base_va)) {
			XNVME_DEBUG("INFO: -EADDRINUSE for the heap at its address; "
				    "mapping it at the host IOVA base");
			err = _rte_vfio_cdev_heap_to_host_base();
			if (!err) {
				err = nvme_controller_open_dmamem_vfio(
					ctrlr->ctrl, &ctrlr->attach.vfio,
					&g_upcie_rte.cdev.iommufd, &g_upcie_rte.mem.heap,
					cdev_path);
			}
		} else if ((err == -EADDRINUSE) && g_ctrlr_count &&
			   (g_upcie_rte.mem.dmem.base_iova ==
			    (uint64_t)g_upcie_rte.mem.dmem.base_va)) {
			XNVME_DEBUG("INFO: -EADDRINUSE for the heap at its address, and another "
				    "controller uses it there; set XNVME_UPCIE_HOST_IOVA_BASE");
		}
		break;
	case XNVME_BE_UPCIE_MODE_UIO_LUT:
		err = nvme_controller_open_dmamem_uio(ctrlr->ctrl, &ctrlr->attach.uio,
						      &g_upcie_rte.mem.heap, dev->ident.uri);
		break;
	case XNVME_BE_UPCIE_MODE_VFIO_TYPE1:
		err = xnvme_be_upcie_type1_attach(ctrlr, dev->ident.uri);
		if (err) {
			break;
		}
		err = nvme_controller_open_dmamem_type1(
			ctrlr->ctrl, &ctrlr->attach.type1, &g_upcie_rte.type1.container,
			&ctrlr->attach.type1_group, &g_upcie_rte.mem.heap, dev->ident.uri);
		if (err && ctrlr->attach.type1_group_attached) {
			vfio_group_close(&ctrlr->attach.type1_group);
			ctrlr->attach.type1_group_attached = 0;
		}
		break;
	default:
		err = -EINVAL;
		break;
	}
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_open_dmamem*(%s); err(%d)", dev->ident.uri,
			    err);
		errno = -err;
		goto failed;
	}

	err = nvme_controller_create_io_qpair_dmamem(
		ctrlr->ctrl, &ctrlr->sync, 16, &g_upcie_rte.mem.heap, &ctrlr->sync_offsets.sq,
		&ctrlr->sync_offsets.cq, &ctrlr->sync_offsets.prp);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_create_io_qpair_dmamem(%d)", err);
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
		/* The socket is not closed here: it is the process's rather
		 * than this controller's, so it goes with the runtime, which
		 * _rte_term() takes down when the last controller closes. */
		free(ctrlr->ctrl);
		free(ctrlr);

		if (--g_ctrlr_count == 0) {
			_rte_term();
		}

		return 0;
	}

	nvme_controller_delete_io_qpair_dmamem(ctrlr->ctrl, &ctrlr->sync, &g_upcie_rte.mem.heap,
					       ctrlr->sync_offsets.sq, ctrlr->sync_offsets.cq,
					       ctrlr->sync_offsets.prp);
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
	state->dmem = &g_upcie_rte.mem.dmem;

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

	err = nvme_controller_qid_alloc(ctrl);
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
		nvme_qid_free(ctrl->qids, allocated);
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
	nvme_qid_free(ctrl->qids, (uint16_t)qid);

	return first ? first : err;
}

#endif

struct xnvme_be_dev g_xnvme_be_upcie_dev = {
#ifdef XNVME_BE_UPCIE_ENABLED
	.dev_open = xnvme_be_upcie_dev_open,
	.dev_close = xnvme_be_upcie_dev_close,
	.id = "upcie",
	.ctrlr_init = xnvme_be_upcie_ctrlr_init,
	.ctrlr_term = xnvme_be_upcie_ctrlr_term,
#else
	.dev_open = xnvme_be_nosys_dev_open,
	.dev_close = xnvme_be_nosys_dev_close,
	.id = "nosys",
	.ctrlr_init = NULL,
	.ctrlr_term = NULL,
#endif
};
