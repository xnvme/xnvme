// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <ctype.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xnvme_dev.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>
#include <upcie/experimental/iommu_map_pa.h>

/* The layout libxnvme_hip.h gives kernels */
_Static_assert(sizeof(struct xnvme_hip_queue) == 64, "Incorrect size");
_Static_assert(offsetof(struct xnvme_hip_queue, timeout_ms) == 48, "Incorrect offset");
_Static_assert(offsetof(struct xnvme_hip_queue, ticks_per_ms) == 56, "Incorrect offset");

/*
 * A queue lies in one uncached region of the CQ mirror's pool: the GPU caches the heap, and the
 * controller reads and writes the queues behind those caches. The SQ is at the start of the
 * region, the CQ at its middle, and the struct the kernel drives in its last bytes.
 */
#define REGION_NBYTES XNVME_BE_UPCIE_HIP_CQMIRROR_CQ_NBYTES
#define CQ_OFFSET (REGION_NBYTES / 2)
#define QPAIR_OFFSET (REGION_NBYTES - sizeof(struct xnvme_hip_queue))
#define DEPTH_MAX ((CQ_OFFSET / sizeof(struct nvme_command)) - 1)
#define NQUEUES XNVME_BE_UPCIE_HIP_CQMIRROR_NSLOTS

/* A controller's doorbell page, as the CPU and, once registered with HIP, the GPU reach it */
struct _hip_doorbells {
	struct xnvme_be_upcie_ctrlr *ctrlr; ///< NULL when free; see 'deferred'
	void *bar0;                         ///< xNVMe's mapping of BAR0, for the CPU
	void *page;                         ///< The doorbell page, as registered with HIP
	void *dev;                          ///< ... as the GPU reaches it; NULL when it does not
	void *own_map;                      ///< Non-NULL when 'page' lies in a mapping of our own
	size_t own_nbytes;
	int dom_fd;          ///< The mapper's fd plus one; 0 when none
	uint64_t dom_handle; ///< 0 when shared
	int deferred;        ///< The controller is gone; released with the runtime
};

struct _hip_gpu_queue {
	struct xnvme_hip_queue *queue; ///< NULL when the record is free
	struct xnvme_be_upcie_ctrlr *ctrlr;
	void *region;
	uint64_t reg_offset; ///< Served: the region's registration with the server
	uint32_t qid;
	void *sq_host;    ///< With XNVME_QUEUE_SQ_HOSTMEM: the SQ, in host memory
	size_t sq_offset; ///< ... from the host heap, unused when served
	size_t sq_nbytes;
	void *sq_rpool;          ///< ... served: the server's PRP pool of the queue
	int sq_served;           ///< ... the server's
	volatile uint32_t *sqdb; ///< Relayed: the doorbells, as the CPU reaches them
	volatile uint32_t *cqdb;
	uint32_t sq_last; ///< Relayed: what the relay wrote last
	uint32_t cq_last;
};

/* Where the GPU writes the doorbell values of a relayed queue: two per record */
struct _hip_relay_slot {
	uint32_t sq_tail;
	uint32_t cq_head;
	uint32_t _rsvd[14];
};

static struct {
	struct _hip_doorbells dbs[XNVME_BE_CREF_MAX_ENTRIES * 2];
	struct _hip_gpu_queue queues[NQUEUES];
	struct _hip_relay_slot *slots; ///< One page, registered with HIP through the CQ mirror
	void *slots_dev;
	_Atomic int relayed[NQUEUES]; ///< Kept apart from the records, which are cleared whole
	pthread_t thread;
	int nrelayed;
	_Atomic int stop;
	_Atomic uint64_t epoch;
} g_gpu;

static struct _hip_gpu_queue *
_gpu_queue_find(struct xnvme_hip_queue *queue)
{
	for (size_t i = 0; i < NQUEUES; ++i) {
		if (g_gpu.queues[i].queue == queue) {
			return &g_gpu.queues[i];
		}
	}

	return NULL;
}

static void *
_bar0_of(struct xnvme_be_upcie_ctrlr *ctrlr, size_t *nbytes)
{
	if (g_upcie_rte.connection.alive) {
		*nbytes = ctrlr->bar0_nbytes;
		return ctrlr->bar0;
	}
	*nbytes = ctrlr->ctrl->dev.func.bars[0].size;

	return ctrlr->ctrl->dev.func.bars[0].region;
}

/* Where the GPU's IOMMU domain translates, the bus address the GPU writes the doorbells at is
 * the physical address of BAR0, so BAR0 is mapped to itself in the GPU's domain */
static int
_doorbells_reach(struct _hip_doorbells *db, const char *bdf, uint64_t bar0_nbytes)
{
	long page = sysconf(_SC_PAGESIZE);
	char gpu_bdf[32] = {0}, path[512], type[32] = {0};
	uint64_t bar0_phys = 0, handle = 0, *phys;
	uint32_t nphys;
	FILE *f;
	int fd, err;

	if (hipDeviceGetPCIBusId(gpu_bdf, sizeof(gpu_bdf), g_upcie_hip_rte.hip_device) !=
	    hipSuccess) {
		return -ENODEV;
	}
	for (char *c = gpu_bdf; *c; ++c) {
		*c = (char)tolower((unsigned char)*c);
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/iommu_group/type", gpu_bdf);
	f = fopen(path, "r");
	if (!f) {
		return 0;
	}
	if (!fgets(type, sizeof(type), f)) {
		type[0] = 0;
	}
	fclose(f);
	if (strncmp(type, "DMA", 3) != 0) {
		return 0;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource", bdf);
	f = fopen(path, "r");
	if (!f || fscanf(f, "%" SCNx64, &bar0_phys) != 1 || !bar0_phys) {
		if (f) {
			fclose(f);
		}
		XNVME_DEBUG("FAILED: reading BAR0 of %s", bdf);
		return -ENODEV;
	}
	fclose(f);

	fd = iommu_map_pa_open();
	if (fd < 0) {
		XNVME_DEBUG("FAILED: iommu_map_pa_open(); the GPU's domain translates and the "
			    "mapper is not there; err(%d)",
			    fd);
		return fd;
	}

	nphys = (uint32_t)((bar0_nbytes + page - 1) / page);
	phys = calloc(nphys, sizeof(*phys));
	if (!phys) {
		close(fd);
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < nphys; ++i) {
		phys[i] = bar0_phys + (uint64_t)i * page;
	}
	err = iommu_map_pa_add(fd, gpu_bdf, -1, bar0_phys, (uint32_t)page, nphys, phys,
			       IOMMU_MAP_PA_PROT_READ | IOMMU_MAP_PA_PROT_WRITE, &handle);
	free(phys);
	if (err == -EADDRINUSE) {
		/* The GPU driver's own mapping at the BAR's address looks like an earlier
		 * opener's; decline rather than hang, unless told it is the latter */
		if (getenv("XNVME_UPCIE_HIP_DOORBELL_SHARE")) {
			handle = 0;
			err = 0;
		} else {
			XNVME_DEBUG("FAILED: BAR0 of %s (0x%" PRIx64 ") collides in the domain "
				    "of %s",
				    bdf, bar0_phys, gpu_bdf);
			close(fd);
			return -EADDRINUSE;
		}
	}
	if (err) {
		XNVME_DEBUG("FAILED: mapping BAR0 of %s into the domain of %s; err(%d)", bdf,
			    gpu_bdf, err);
		close(fd);
		return err;
	}

	db->dom_fd = fd + 1;
	db->dom_handle = handle;

	return 0;
}

static void
_doorbells_unreach(struct _hip_doorbells *db)
{
	if (db->dom_fd) {
		if (db->dom_handle) {
			iommu_map_pa_del(db->dom_fd - 1, db->dom_handle);
		}
		close(db->dom_fd - 1);
	}
	db->dom_fd = 0;
	db->dom_handle = 0;
}

/* Registers the doorbell page at 'bar0' with HIP, as memory-mapped I/O */
static int
_doorbells_register(struct _hip_doorbells *db, void *bar0)
{
	void *page = (char *)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET;
	void *dev = NULL;

	if (hipHostRegister(page, (size_t)sysconf(_SC_PAGESIZE), hipHostRegisterIoMemory) !=
	    hipSuccess) {
		/* An expected failure; not left for the caller's hipGetLastError() */
		(void)hipGetLastError();
		return -ENOTSUP;
	}
	db->page = page;
	if (hipHostGetDevicePointer(&dev, page, 0) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipHostGetDevicePointer(doorbells)");
		(void)hipGetLastError();
		return -ENOTSUP;
	}
	db->dev = dev;

	return 0;
}

/*
 * hipHostUnregister() waits for every stream of the device, the CQ mirror's included, whose
 * kernel runs for as long as a CQ is mirrored; so the unregistering waits for the runtime when
 * one is. The mapping in the GPU's domain goes now, so a reopened controller can map BAR0 again.
 */
static void
_doorbells_release(struct _hip_doorbells *db, int force)
{
	if (db->page && !force && xnvme_be_upcie_hip_cqmirror_nactive()) {
		_doorbells_unreach(db);
		db->deferred = 1;
		db->ctrlr = NULL;
		return;
	}
	if (db->page) {
		hipHostUnregister(db->page);
	}
	if (db->own_map) {
		munmap(db->own_map, db->own_nbytes);
	}
	_doorbells_unreach(db);
	memset(db, 0, sizeof(*db));
}

/*
 * Gives the doorbells of the controller of 'dev' to the GPU, on the first GPU-issued queue of the
 * controller: through xNVMe's own mapping of BAR0, else through one of BAR0 in sysfs. A
 * controller whose doorbells the GPU cannot reach gets a record without 'dev', so it is not tried
 * again.
 */
static int
_doorbells_get(struct xnvme_dev *dev, struct xnvme_be_upcie_ctrlr *ctrlr,
	       struct _hip_doorbells **found)
{
	const char *bdf = dev->ident.uri;
	struct _hip_doorbells *db = NULL;
	size_t bar0_nbytes;
	void *bar0 = _bar0_of(ctrlr, &bar0_nbytes);
	char path[512];
	void *mapped;
	int fd;

	for (size_t i = 0; i < sizeof(g_gpu.dbs) / sizeof(*g_gpu.dbs); ++i) {
		if (g_gpu.dbs[i].ctrlr == ctrlr) {
			*found = &g_gpu.dbs[i];
			return 0;
		}
		if (!db && !g_gpu.dbs[i].ctrlr && !g_gpu.dbs[i].deferred) {
			db = &g_gpu.dbs[i];
		}
	}
	if (!bar0 || !bar0_nbytes) {
		XNVME_DEBUG("FAILED: the controller's BAR0 is not mapped here");
		return -ENOTCONN;
	}
	if (!db) {
		XNVME_DEBUG("FAILED: no room to record the doorbells of another controller");
		return -ENOSPC;
	}
	db->ctrlr = ctrlr;
	db->bar0 = bar0;
	*found = db;

	if (_doorbells_reach(db, bdf, bar0_nbytes)) {
		return 0;
	}
	if (!_doorbells_register(db, bar0) || db->page) {
		goto exit;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		XNVME_DEBUG("FAILED: open(%s); errno(%d)", path, errno);
		goto exit;
	}
	mapped = mmap(NULL, bar0_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (mapped == MAP_FAILED) {
		XNVME_DEBUG("FAILED: mmap(%s); errno(%d)", path, errno);
		goto exit;
	}
	if (_doorbells_register(db, mapped) && !db->page) {
		munmap(mapped, bar0_nbytes);
		goto exit;
	}
	db->own_map = mapped;
	db->own_nbytes = bar0_nbytes;

exit:
	if (!db->dev) {
		XNVME_DEBUG("INFO: HIP does not register the doorbells of %s for the GPU", bdf);
		if (!db->page) {
			_doorbells_unreach(db);
		}
	}

	return 0;
}

static void *
_relay_main(void *XNVME_UNUSED(arg))
{
	while (!atomic_load_explicit(&g_gpu.stop, memory_order_acquire)) {
		int idle = 1;

		for (size_t i = 0; i < NQUEUES; ++i) {
			struct _hip_gpu_queue *rec = &g_gpu.queues[i];
			volatile struct _hip_relay_slot *slot = &g_gpu.slots[i];
			uint32_t val;

			if (!atomic_load_explicit(&g_gpu.relayed[i], memory_order_acquire)) {
				continue;
			}
			/* The GPU wrote the entries before the value, with a system-scope fence */
			val = slot->sq_tail;
			if (val != rec->sq_last) {
				atomic_thread_fence(memory_order_seq_cst);
				*rec->sqdb = val;
				rec->sq_last = val;
				idle = 0;
			}
			val = slot->cq_head;
			if (val != rec->cq_last) {
				atomic_thread_fence(memory_order_seq_cst);
				*rec->cqdb = val;
				rec->cq_last = val;
				idle = 0;
			}
		}
		atomic_fetch_add_explicit(&g_gpu.epoch, 1, memory_order_release);
		if (idle) {
			sched_yield();
		}
	}

	return NULL;
}

/* Waits for the relay to have passed over every record once more */
static void
_relay_quiesce(void)
{
	uint64_t epoch = atomic_load_explicit(&g_gpu.epoch, memory_order_acquire);

	while (atomic_load_explicit(&g_gpu.epoch, memory_order_acquire) < epoch + 2) {
		sched_yield();
	}
}

static int
_relay_slots_init(void)
{
	struct _hip_relay_slot *slots = NULL;
	size_t nbytes = (size_t)sysconf(_SC_PAGESIZE);
	int err;

	_Static_assert(sizeof(struct _hip_relay_slot) * NQUEUES <= 4096, "Relay slots overflow");

	if (g_gpu.slots) {
		return 0;
	}
	if (posix_memalign((void **)&slots, nbytes, nbytes)) {
		return -ENOMEM;
	}
	memset(slots, 0, nbytes);
	err = xnvme_be_upcie_hip_cqmirror_host_devptr(slots, nbytes, slots, &g_gpu.slots_dev);
	if (err) {
		XNVME_DEBUG("FAILED: registering the relay's page with HIP; err(%d)", err);
		free(slots);
		return err;
	}
	g_gpu.slots = slots;

	return 0;
}

/* Starts relaying the doorbells of 'rec', the record at index 'idx' */
static int
_relay_start(struct _hip_gpu_queue *rec, size_t idx, void *bar0, int dstrd)
{
	int err;

	g_gpu.slots[idx].sq_tail = 0;
	g_gpu.slots[idx].cq_head = 0;
	rec->sq_last = 0;
	rec->cq_last = 0;
	rec->sqdb = (volatile uint32_t *)((uint8_t *)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET +
					  ((size_t)(2 * rec->qid) << (2 + dstrd)));
	rec->cqdb = (volatile uint32_t *)((uint8_t *)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET +
					  ((size_t)(2 * rec->qid + 1) << (2 + dstrd)));

	if (!g_gpu.nrelayed) {
		atomic_store(&g_gpu.stop, 0);
		err = pthread_create(&g_gpu.thread, NULL, _relay_main, NULL);
		if (err) {
			XNVME_DEBUG("FAILED: pthread_create(relay); err(%d)", err);
			return -err;
		}
		// The name is documented: callers find the relay by it
		err = pthread_setname_np(g_gpu.thread, "xnvme-hip-relay");
		if (err) {
			XNVME_DEBUG("FAILED: pthread_setname_np(relay); err(%d)", err);
		}
	}
	g_gpu.nrelayed++;
	atomic_store_explicit(&g_gpu.relayed[idx], 1, memory_order_release);

	return 0;
}

static void
_relay_stop(struct _hip_gpu_queue *rec)
{
	size_t idx = (size_t)(rec - g_gpu.queues);

	if (!atomic_load(&g_gpu.relayed[idx])) {
		return;
	}
	atomic_store_explicit(&g_gpu.relayed[idx], 0, memory_order_release);
	if (--g_gpu.nrelayed) {
		_relay_quiesce();
		return;
	}
	atomic_store_explicit(&g_gpu.stop, 1, memory_order_release);
	pthread_join(g_gpu.thread, NULL);
}

/* The SQ in host memory, as the GPU reaches it, through the registration the CQ mirror shares */
static int
_sq_host_devptr(struct _hip_gpu_queue *rec, void **sq_dev)
{
	struct dmamem *host = &g_upcie_rte.mem.dmem;
	int err;

	err = xnvme_be_upcie_hip_cqmirror_host_devptr(host->cpu_va, host->size, rec->sq_host,
						      sq_dev);
	if (err) {
		XNVME_DEBUG("FAILED: the GPU does not reach the host SQ; err(%d)", err);
	}

	return err;
}

static int
_sq_host_alloc(struct _hip_gpu_queue *rec, void **sq_dev, uint64_t *sq_iova)
{
	int err;

	err = dmamem_heap_alloc_aligned(&g_upcie_rte.mem.heap, rec->sq_nbytes, 4096,
					&rec->sq_offset);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_alloc_aligned(host sq); err(%d)", err);
		return err;
	}
	rec->sq_host = dmamem_heap_at_va(&g_upcie_rte.mem.heap, rec->sq_offset);
	memset(rec->sq_host, 0, rec->sq_nbytes);

	err = _sq_host_devptr(rec, sq_dev);
	if (err) {
		dmamem_heap_free(&g_upcie_rte.mem.heap, rec->sq_offset);
		rec->sq_host = NULL;
		return err;
	}
	*sq_iova = dmamem_heap_at_iova(&g_upcie_rte.mem.heap, rec->sq_offset);

	return 0;
}

static void
_sq_host_free(struct _hip_gpu_queue *rec)
{
	if (!rec->sq_host) {
		return;
	}
	if (!rec->sq_served) {
		dmamem_heap_free(&g_upcie_rte.mem.heap, rec->sq_offset);
	}
	free(rec->sq_rpool);
	rec->sq_host = NULL;
	rec->sq_rpool = NULL;
	rec->sq_served = 0;
}

static int
_iova_contiguous(struct dmamem *dmem, void *va, size_t nbytes)
{
	uint64_t base = dmamem_va_to_iova(dmem, va);

	for (size_t off = 4096; off < nbytes; off += 4096) {
		if (dmamem_va_to_iova(dmem, (uint8_t *)va + off) != base + off) {
			return 0;
		}
	}

	return 1;
}

/* Gives the region an address the controller reaches: a mapping here, or a registration with
 * the server */
static int
_region_attach(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec,
	       uint64_t *region_iova)
{
	const struct hostmem_shared_desc *desc = NULL;
	int dmabuf_fd = -1;
	hipError_t res;
	int err;

	if (!g_upcie_rte.connection.alive) {
		return xnvme_be_upcie_dmamem_map(state->dmem, rec->region, REGION_NBYTES,
						 region_iova);
	}

	res = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)rec->region,
					     REGION_NBYTES, hipMemRangeHandleTypeDmaBufFd, 0);
	if (res != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemGetHandleForAddressRange(region); res(%d)", res);
		return -EIO;
	}
	err = xnvme_be_upcie_cplane_register_client_mem(
		state->ctrlr, dmabuf_fd, REGION_NBYTES,
		(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize, &desc, &rec->reg_offset);
	close(dmabuf_fd);
	if (err) {
		XNVME_DEBUG("FAILED: registering the region with the server; err(%d)", err);
		rec->reg_offset = 0;
	}

	return err;
}

static void
_region_detach(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec)
{
	if (!g_upcie_rte.connection.alive) {
		xnvme_be_upcie_dmamem_unmap(state->dmem, rec->region);
	} else if (rec->reg_offset) {
		xnvme_be_upcie_cplane_unregister_client_mem(state->ctrlr, rec->reg_offset);
		rec->reg_offset = 0;
	}
}

static void
_gpu_queue_unwind(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec, int attached)
{
	_relay_stop(rec);
	_sq_host_free(rec);
	if (attached) {
		_region_detach(state, rec);
	}
	xnvme_be_upcie_hip_cqmirror_cq_release(rec->region);
	memset(rec, 0, sizeof(*rec));
}

/*
 * Deletes the queue pair at the controller and unwinds the record. A delete that fails leaves the
 * queue memory with the controller, so the region stays attached and out of the pool, and the
 * host SQ stays allocated; only the client's request pool of a served SQ is freed, since the
 * controller does not access it.
 */
static void
_gpu_queue_release(struct xnvme_dev *dev, struct xnvme_be_upcie_state *state,
		   struct _hip_gpu_queue *rec)
{
	int err;

	if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_cplane_free_qpair_at(state->ctrlr, rec->qid);
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_delete_id(dev, rec->qid);
	}
	if (err) {
		XNVME_DEBUG("FAILED: deleting qid %u; err(%d), keeping its memory", rec->qid, err);
		_relay_stop(rec);
		free(rec->sq_rpool);
		memset(rec, 0, sizeof(*rec));
		return;
	}
	_gpu_queue_unwind(state, rec, 1);
}

/* Creates the queue pair at the controller, with its SQ in host memory or in the region */
static int
_gpu_queue_create_at(struct xnvme_dev *dev, struct _hip_gpu_queue *rec, int hostmem,
		     uint64_t region_iova, uint16_t entries, void **sq_dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct nvme_qpair served = {0};
	uint64_t sq_iova = region_iova;
	int err;

	if (g_upcie_rte.connection.alive) {
		if (!hostmem) {
			return xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, rec->reg_offset,
								    0, CQ_OFFSET, entries, NULL,
								    &rec->qid);
		}
		err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, rec->reg_offset,
							   NVME_CPLANE_QUEUE_IN_HEAP, CQ_OFFSET,
							   entries, &served, NULL);
		if (err) {
			return err;
		}
		rec->qid = served.qid;
		rec->sq_host = served.sq;
		rec->sq_rpool = served.rpool;
		rec->sq_served = 1;

		// On failure the queue pair still exists, and the caller deletes it
		return _sq_host_devptr(rec, sq_dev);
	}

	if (hostmem) {
		err = _sq_host_alloc(rec, sq_dev, &sq_iova);
		if (err) {
			return err;
		}
	}
	err = xnvme_be_upcie_ctrlr_qpair_create_at(dev, sq_iova, region_iova + CQ_OFFSET, entries,
						   &rec->qid);
	if (err) {
		_sq_host_free(rec);
	}

	return err;
}

static int
_xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
			struct xnvme_hip_queue **queue)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int hostmem = opts & XNVME_QUEUE_SQ_HOSTMEM;
	/* One more entry than asked for: the spec wants room where ordering is not guaranteed */
	uint16_t entries = depth + 1;
	size_t sq_nbytes = (size_t)entries * sizeof(struct nvme_command);
	size_t cq_nbytes = (size_t)entries * sizeof(struct nvme_completion);
	size_t device_pagesize = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	struct xnvme_hip_queue _qpair = {0};
	struct _hip_doorbells *db;
	struct _hip_gpu_queue *rec;
	uint64_t region_iova = 0;
	int wall_clock_khz = 0;
	size_t sqdb, cqdb;
	int relay, dstrd;
	int err;

	if (!depth || (depth > DEPTH_MAX)) {
		XNVME_DEBUG("FAILED: depth(%u) is not within [1,%zu]", depth, (size_t)DEPTH_MAX);
		return -EINVAL;
	}

	err = _doorbells_get(dev, state->ctrlr, &db);
	if (err) {
		return err;
	}
	// HIP may register the doorbells and the GPU's stores still not reach the controller
	relay = !db->dev || (opts & XNVME_QUEUE_DOORBELL_RELAY);
	if (!db->dev && !(opts & XNVME_QUEUE_DOORBELL_RELAY)) {
		XNVME_DEBUG("FAILED: the GPU does not reach the doorbells; "
			    "XNVME_QUEUE_DOORBELL_RELAY has a host thread write them");
		return -ENOTSUP;
	}

	/* Served: contiguity across GPU pages cannot be checked here */
	if (g_upcie_rte.connection.alive &&
	    ((cq_nbytes > device_pagesize) || (!hostmem && (sq_nbytes > device_pagesize)))) {
		XNVME_DEBUG("FAILED: a served queue of depth(%u) spans GPU pages", depth);
		return -ERANGE;
	}

	if (hipDeviceGetAttribute(&wall_clock_khz, hipDeviceAttributeWallClockRate,
				  g_upcie_hip_rte.hip_device) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipDeviceGetAttribute(hipDeviceAttributeWallClockRate)");
		return -EIO;
	}
	if (wall_clock_khz <= 0) {
		/* Seen on an emulated GPU; a guessed rate would give wrong timeouts */
		XNVME_DEBUG(
			"INFO: the GPU reports no wall clock rate; kernels wait without timeout");
		wall_clock_khz = 0;
	}

	dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(db->bar0));

	if (relay) {
		err = _relay_slots_init();
		if (err) {
			return err;
		}
	}

	rec = _gpu_queue_find(NULL);
	if (!rec) {
		XNVME_DEBUG("FAILED: no room to record another GPU-issued queue");
		return -ENOSPC;
	}
	rec->ctrlr = state->ctrlr;
	rec->sq_nbytes = (sq_nbytes + 4095) & ~(size_t)4095;

	/* Zeroed: an entry with its phase bit set reads as a completion */
	rec->region = xnvme_be_upcie_hip_cqmirror_cq_alloc();
	if (!rec->region) {
		err = -errno;
		XNVME_DEBUG("FAILED: allocating the queue memory; err(%d)", err);
		memset(rec, 0, sizeof(*rec));
		return err;
	}

	err = _region_attach(state, rec, &region_iova);
	if (err) {
		XNVME_DEBUG("FAILED: the queue memory has no address the controller reaches; "
			    "err(%d)",
			    err);
		_gpu_queue_unwind(state, rec, 0);
		return err;
	}
	if (!g_upcie_rte.connection.alive &&
	    ((!hostmem && !_iova_contiguous(state->dmem, rec->region, sq_nbytes)) ||
	     !_iova_contiguous(state->dmem, (uint8_t *)rec->region + CQ_OFFSET, cq_nbytes))) {
		XNVME_DEBUG("FAILED: a queue of depth(%u) spans GPU pages at discontiguous IOVAs",
			    depth);
		_gpu_queue_unwind(state, rec, 1);
		return -ERANGE;
	}

	_qpair.sq = rec->region;
	err = _gpu_queue_create_at(dev, rec, hostmem, region_iova, entries, &_qpair.sq);
	if (err) {
		XNVME_DEBUG("FAILED: creating the queue; err(%d)", err);
		if (rec->sq_served) {
			// The served queue pair exists; a failed delete keeps the memory it uses
			_gpu_queue_release(dev, state, rec);
		} else {
			_gpu_queue_unwind(state, rec, 1);
		}
		return err;
	}

	sqdb = (size_t)(2 * rec->qid) << (2 + dstrd);
	cqdb = (size_t)(2 * rec->qid + 1) << (2 + dstrd);
	if (relay) {
		size_t idx = (size_t)(rec - g_gpu.queues);

		err = _relay_start(rec, idx, db->bar0, dstrd);
		if (err) {
			_gpu_queue_release(dev, state, rec);
			return err;
		}
		_qpair.sqdb = (uint8_t *)g_gpu.slots_dev + idx * sizeof(struct _hip_relay_slot) +
			      offsetof(struct _hip_relay_slot, sq_tail);
		_qpair.cqdb = (uint8_t *)g_gpu.slots_dev + idx * sizeof(struct _hip_relay_slot) +
			      offsetof(struct _hip_relay_slot, cq_head);
	} else if ((rec->qid > UINT16_MAX) || (cqdb + 4 > (size_t)sysconf(_SC_PAGESIZE))) {
		/* The GPU reaches only the doorbell page registered with it */
		XNVME_DEBUG("FAILED: the doorbells of queue(%u) lie past the page the GPU reaches",
			    rec->qid);
		_gpu_queue_release(dev, state, rec);
		return -EPROTO;
	} else {
		_qpair.sqdb = (uint8_t *)db->dev + sqdb;
		_qpair.cqdb = (uint8_t *)db->dev + cqdb;
	}
	_qpair.cq = (uint8_t *)rec->region + CQ_OFFSET;
	_qpair.qid = (uint16_t)rec->qid;
	_qpair.depth = entries;
	_qpair.phase = 1;
	_qpair.timeout_ms = state->ctrlr->ctrl->base.timeout_ms;
	_qpair.ticks_per_ms = (uint64_t)wall_clock_khz;

	rec->queue = (struct xnvme_hip_queue *)((uint8_t *)rec->region + QPAIR_OFFSET);
	if (hipMemcpy(rec->queue, &_qpair, sizeof(_qpair), hipMemcpyHostToDevice) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemcpy(qpair)");
		_gpu_queue_release(dev, state, rec);
		return -EIO;
	}

	*queue = rec->queue;

	return 0;
}

int
xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
		       struct xnvme_hip_queue **queue)
{
	int prev, err;

	if (!dev || !queue) {
		return -EINVAL;
	}

	/* Taken first, so a close cannot tear the runtime down in between */
	xnvme_lock();
	if (!g_upcie_hip_rte.is_initialized) {
		XNVME_DEBUG("FAILED: no upcie-hip device is open");
		xnvme_unlock();
		return -ENOTCONN;
	}
	err = xnvme_be_upcie_hip_device_enter(&prev);
	if (!err) {
		err = _xnvme_hip_queue_create(dev, depth, opts, queue);
		xnvme_be_upcie_hip_device_leave(prev);
	}
	xnvme_unlock();

	return err;
}

void
xnvme_hip_queue_destroy(struct xnvme_dev *dev, struct xnvme_hip_queue *queue)
{
	struct xnvme_be_upcie_state *state;
	struct _hip_gpu_queue *rec;
	int prev;

	if (!dev || !queue) {
		return;
	}

	xnvme_lock();
	rec = _gpu_queue_find(queue);
	if (!rec || !g_upcie_hip_rte.is_initialized || xnvme_be_upcie_hip_device_enter(&prev)) {
		XNVME_DEBUG("FAILED: no GPU-issued queue at %p to destroy", (void *)queue);
		xnvme_unlock();
		return;
	}
	state = &xnvme_be_state(dev)->upcie_state;
	if (rec->ctrlr != state->ctrlr) {
		/* Its controller was closed: the qid and the registration name nothing here */
		XNVME_DEBUG("FAILED: the queue at %p is not of this device's controller",
			    (void *)queue);
		xnvme_be_upcie_hip_device_leave(prev);
		xnvme_unlock();
		return;
	}
	_gpu_queue_release(dev, state, rec);
	xnvme_be_upcie_hip_device_leave(prev);
	xnvme_unlock();
}

void
xnvme_be_upcie_hip_gpu_ctrlr_term(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	int prev;

	/* Queues left on the controller: their memory goes with the runtime, their relay now, and
	 * xnvme_hip_queue_destroy() does not reach them through another controller */
	for (size_t i = 0; i < NQUEUES; ++i) {
		struct _hip_gpu_queue *rec = &g_gpu.queues[i];

		if (rec->queue && (rec->ctrlr == ctrlr)) {
			_relay_stop(rec);
			rec->ctrlr = NULL;
		}
	}
	for (size_t i = 0; i < sizeof(g_gpu.dbs) / sizeof(*g_gpu.dbs); ++i) {
		if (g_gpu.dbs[i].ctrlr != ctrlr) {
			continue;
		}
		if (xnvme_be_upcie_hip_device_enter(&prev)) {
			g_gpu.dbs[i].deferred = 1;
			g_gpu.dbs[i].ctrlr = NULL;
			continue;
		}
		_doorbells_release(&g_gpu.dbs[i], 0);
		xnvme_be_upcie_hip_device_leave(prev);
	}
}

void
xnvme_be_upcie_hip_gpu_ctrlr_unmapped(void)
{
	size_t nbytes = (size_t)sysconf(_SC_PAGESIZE);

	for (size_t i = 0; i < sizeof(g_gpu.dbs) / sizeof(*g_gpu.dbs); ++i) {
		struct _hip_doorbells *db = &g_gpu.dbs[i];
		void *held;

		if (!db->deferred || !db->page || db->own_map) {
			continue;
		}
		held = mmap(db->page, nbytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (held == MAP_FAILED) {
			XNVME_DEBUG("FAILED: reserving the doorbell page at %p; errno(%d)",
				    db->page, errno);
			continue;
		}
		if (held != db->page) {
			XNVME_DEBUG("FAILED: the doorbell page at %p is still mapped", db->page);
			munmap(held, nbytes);
			continue;
		}
		db->own_map = held;
		db->own_nbytes = nbytes;
	}
}

void
xnvme_be_upcie_hip_gpu_term(void)
{
	int prev, entered;

	for (size_t i = 0; i < NQUEUES; ++i) {
		_relay_stop(&g_gpu.queues[i]);
		_sq_host_free(&g_gpu.queues[i]);
		memset(&g_gpu.queues[i], 0, sizeof(g_gpu.queues[i]));
	}

	entered = !xnvme_be_upcie_hip_device_enter(&prev);
	for (size_t i = 0; i < sizeof(g_gpu.dbs) / sizeof(*g_gpu.dbs); ++i) {
		if (entered) {
			_doorbells_release(&g_gpu.dbs[i], 1);
		} else {
			memset(&g_gpu.dbs[i], 0, sizeof(g_gpu.dbs[i]));
		}
	}
	if (entered) {
		xnvme_be_upcie_hip_device_leave(prev);
	}

	/* The CQ mirror's teardown has unregistered the page */
	free(g_gpu.slots);
	g_gpu.slots = NULL;
	g_gpu.slots_dev = NULL;
}

#else

int
xnvme_hip_queue_create(struct xnvme_dev *XNVME_UNUSED(dev), uint16_t XNVME_UNUSED(depth),
		       int XNVME_UNUSED(opts), struct xnvme_hip_queue **XNVME_UNUSED(queue))
{
	return -ENOSYS;
}

void
xnvme_hip_queue_destroy(struct xnvme_dev *XNVME_UNUSED(dev),
			struct xnvme_hip_queue *XNVME_UNUSED(queue))
{
}

#endif
