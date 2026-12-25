// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <xnvme_dev.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

/*
 * The queues lie in one uncached allocation, the pool: the GPU caches memory from hipMalloc(), and
 * the controller reads and writes the queues behind those caches. The pool is one buffer object,
 * as a buffer object registered after another one is not reached at the addresses the GPU uses.
 * It is mapped once in the HIP dmem, or, for a client of a HOMI server, registered with the
 * server once for each controller.
 *
 * A queue has a region of the pool: the SQ at its start, unless XNVME_QUEUE_SQ_HOSTMEM places the
 * SQ in host memory, the CQ at its middle, and the struct the kernel drives in its last bytes.
 */
#define NQUEUES 64
#define REGION_NBYTES (256UL << 10)
#define POOL_NBYTES (NQUEUES * REGION_NBYTES)
#define CQ_OFFSET (REGION_NBYTES / 2)
#define QPAIR_OFFSET (REGION_NBYTES - sizeof(struct xnvme_hip_queue))
#define DEPTH_MAX ((CQ_OFFSET / sizeof(struct nvme_command)) - 1)

struct _hip_gpu_queue {
	struct xnvme_hip_queue *queue; ///< NULL when the record is free
	struct xnvme_be_upcie_ctrlr *ctrlr;
	void *region;
	int lost; ///< Deleting the queue failed: the controller may still use the region
	uint32_t qid;
	void *hsq; ///< XNVME_QUEUE_SQ_HOSTMEM: the SQ in host memory, registered with HIP
	size_t hsq_nbytes;
	size_t hsq_offset;  ///< Not served: the SQ's offset in the host heap
	void *hsq_rpool;    ///< Served: allocated with the server's queue pair
	int hsq_served;     ///< The SQ is in the server's heap
	int hsq_registered; ///< Whether the SQ is ours to hipHostUnregister()
};

/* Changed under xnvme_lock() */
static struct {
	struct _hip_gpu_queue queues[NQUEUES];
	void *pool;    ///< REGION_NBYTES for each record, at the record's index
	int pool_dmem; ///< Not served: whether the pool is registered in the HIP dmem
} g_hip_gpu;

static struct _hip_gpu_queue *
_hip_gpu_queue_find(struct xnvme_hip_queue *queue)
{
	for (size_t i = 0; i < NQUEUES; ++i) {
		if ((g_hip_gpu.queues[i].queue == queue) && !g_hip_gpu.queues[i].lost) {
			return &g_hip_gpu.queues[i];
		}
	}

	return NULL;
}

static void *
_hip_bar0_of(struct xnvme_be_upcie_ctrlr *ctrlr, size_t *nbytes)
{
	if (g_upcie_rte.connection.alive) {
		*nbytes = ctrlr->bar0_nbytes;
		return ctrlr->bar0;
	}
	*nbytes = ctrlr->ctrl->func.bars[0].size;

	return ctrlr->ctrl->func.bars[0].region;
}

/* xnvme_hip_queue_create() returns -ENOTSUP only where the doorbell page is not registered, so
 * other errors of that value become -EIO */
static int
_hip_not_doorbell_err(int err)
{
	return ((err == -ENOTSUP) || (err == -EOPNOTSUPP)) ? -EIO : err;
}

/* Registers the doorbell page of BAR0 with HIP once per controller, so a kernel can store
 * to the doorbells */
static int
_hip_doorbells_init(struct xnvme_be_upcie_hip_ctrlr *slot)
{
	size_t nbytes = 0;
	void *bar0 = _hip_bar0_of(slot->ctrlr, &nbytes);
	hipError_t herr;
	void *page;

	if (slot->db_dev) {
		return 0;
	}
	if (!bar0 || !nbytes) {
		return -EINVAL;
	}

	if (nbytes < XNVME_BE_UPCIE_DOORBELL_OFFSET + (size_t)getpagesize()) {
		return -EINVAL;
	}
	page = (char *)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET;

	/* hipHostRegister() fails on a page of the mapping that was never accessed; the value
	 * read from a doorbell is vendor specific, and discarded */
	(void)*(volatile uint32_t *)page;

	herr = hipHostRegister(page, getpagesize(),
			       hipHostRegisterMapped | hipHostRegisterIoMemory);
	if ((herr != hipSuccess) && (herr != hipErrorHostMemoryAlreadyRegistered)) {
		XNVME_DEBUG("FAILED: hipHostRegister(doorbells); hipError_t(%d)", herr);
		/* Not left for the caller's hipGetLastError() */
		(void)hipGetLastError();
		return -ENOTSUP;
	}
	slot->db_registered = (herr == hipSuccess);

	herr = hipHostGetDevicePointer(&slot->db_dev, page, 0);
	if (herr != hipSuccess) {
		XNVME_DEBUG("FAILED: hipHostGetDevicePointer(doorbells); hipError_t(%d)", herr);
		(void)hipGetLastError();
		if (slot->db_registered) {
			hipHostUnregister(page);
		}
		slot->db_registered = 0;
		slot->db_dev = NULL;
		return -ENOTSUP;
	}
	slot->db_bar0 = bar0;

	return 0;
}

/* Gives the GPU the address of a SQ in host memory; -EIO where HIP does not register it */
static int
_hip_host_sq_register(struct _hip_gpu_queue *rec, void **sq_dev)
{
	hipError_t herr;

	/* Already registered where the CQ mirror registered the whole host heap */
	herr = hipHostRegister(rec->hsq, rec->hsq_nbytes, hipHostRegisterMapped);
	if ((herr != hipSuccess) && (herr != hipErrorHostMemoryAlreadyRegistered)) {
		XNVME_DEBUG("FAILED: hipHostRegister(host sq); hipError_t(%d)", herr);
		(void)hipGetLastError();
		return -EIO;
	}
	(void)hipGetLastError();
	rec->hsq_registered = (herr == hipSuccess);

	herr = hipHostGetDevicePointer(sq_dev, rec->hsq, 0);
	if (herr != hipSuccess) {
		XNVME_DEBUG("FAILED: hipHostGetDevicePointer(host sq); hipError_t(%d)", herr);
		(void)hipGetLastError();
		if (rec->hsq_registered) {
			hipHostUnregister(rec->hsq);
		}
		rec->hsq_registered = 0;
		return -EIO;
	}

	return 0;
}

/* Allocates the SQ from the host heap, which the controller reaches at 'sq_iova' */
static int
_hip_host_sq_alloc(struct _hip_gpu_queue *rec, size_t nbytes, void **sq_dev, uint64_t *sq_iova)
{
	const size_t page = 4096;
	int err;

	rec->hsq_nbytes = (nbytes + page - 1) & ~(page - 1);
	err = dmamem_heap_alloc_aligned(&g_upcie_rte.mem.heap, rec->hsq_nbytes, page,
					&rec->hsq_offset);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_alloc_aligned(host sq); err(%d)", err);
		rec->hsq_nbytes = 0;
		return err;
	}
	rec->hsq = dmamem_heap_at_va(&g_upcie_rte.mem.heap, rec->hsq_offset);
	memset(rec->hsq, 0, rec->hsq_nbytes);

	err = _hip_host_sq_register(rec, sq_dev);
	if (err) {
		dmamem_heap_free(&g_upcie_rte.mem.heap, rec->hsq_offset);
		rec->hsq = NULL;
		rec->hsq_nbytes = 0;
		return err;
	}
	*sq_iova = dmamem_heap_at_iova(&g_upcie_rte.mem.heap, rec->hsq_offset);

	return 0;
}

static void
_hip_host_sq_free(struct _hip_gpu_queue *rec)
{
	if (rec->hsq) {
		if (rec->hsq_registered) {
			hipHostUnregister(rec->hsq);
		}
		if (!rec->hsq_served && g_upcie_rte.mem.heap_alive) {
			dmamem_heap_free(&g_upcie_rte.mem.heap, rec->hsq_offset);
		}
	}
	free(rec->hsq_rpool);
	rec->hsq = NULL;
	rec->hsq_rpool = NULL;
}

/*
 * Allocates the pool on first use, and gives it an address the controller reaches: a mapping in
 * the HIP dmem, once, or a registration with the server, once for each controller
 */
static int
_hip_pool_attach(struct xnvme_be_upcie_state *state, struct xnvme_be_upcie_hip_ctrlr *slot)
{
	const size_t page = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	const struct hostmem_shared_desc *desc = NULL;
	int dmabuf_fd = -1;
	hipError_t herr;
	int err;

	if (!g_hip_gpu.pool) {
		herr = hipExtMallocWithFlags(&g_hip_gpu.pool, POOL_NBYTES,
					     hipDeviceMallocUncached);
		if (herr != hipSuccess) {
			XNVME_DEBUG("FAILED: hipExtMallocWithFlags(pool); hipError_t(%d)", herr);
			(void)hipGetLastError();
			g_hip_gpu.pool = NULL;
			return -ENOMEM;
		}
	}

	if (!g_upcie_rte.connection.alive) {
		if (g_hip_gpu.pool_dmem) {
			return 0;
		}
		err = xnvme_be_upcie_dmamem_map(state->dmem, g_hip_gpu.pool, POOL_NBYTES, NULL);
		if (err) {
			XNVME_DEBUG("FAILED: mapping the pool in the HIP dmem; err(%d)", err);
			return _hip_not_doorbell_err(err);
		}
		g_hip_gpu.pool_dmem = 1;

		return 0;
	}

	if (slot->qpool_reg_offset) {
		return 0;
	}
	/* Served queues must fit a GPU page, which a region of an aligned pool does */
	if ((uintptr_t)g_hip_gpu.pool & (page - 1)) {
		XNVME_DEBUG("FAILED: pool(%p) is not aligned to the GPU page(%zu)", g_hip_gpu.pool,
			    page);
		return -EINVAL;
	}
	herr = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)g_hip_gpu.pool,
					      POOL_NBYTES, hipMemRangeHandleTypeDmaBufFd, 0);
	if (herr != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemGetHandleForAddressRange(pool); hipError_t(%d)", herr);
		(void)hipGetLastError();
		return -EIO;
	}
	err = xnvme_be_upcie_cplane_register_client_mem(state->ctrlr, dmabuf_fd, POOL_NBYTES,
							(uint32_t)page, &desc,
							&slot->qpool_reg_offset);
	close(dmabuf_fd);
	if (err) {
		XNVME_DEBUG("FAILED: registering the pool with the server; err(%d)", err);
		slot->qpool_reg_offset = 0;
	}

	return _hip_not_doorbell_err(err);
}

static void
_hip_gpu_queue_unwind(struct _hip_gpu_queue *rec)
{
	_hip_host_sq_free(rec);
	memset(rec, 0, sizeof(*rec));
}

/* The controller may still use the queue, so its region and SQ are not freed, see
 * xnvme_be_upcie_hip_gpu_term() */
static void
_hip_gpu_queue_lose(struct _hip_gpu_queue *rec)
{
	rec->queue = NULL;
	rec->lost = 1;
}

/*
 * Deletes the queue pair at the controller and unwinds the record. A delete that fails leaves the
 * queue memory with the controller, so the record is kept as lost and its region is not reused.
 */
static void
_hip_gpu_queue_release(struct xnvme_dev *dev, struct xnvme_be_upcie_state *state,
		       struct _hip_gpu_queue *rec)
{
	int err;

	if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_cplane_free_qpair_at(state->ctrlr, rec->qid);
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_delete_id(dev, rec->qid);
	}
	if (err) {
		XNVME_DEBUG("FAILED: deleting qid(%u); err(%d), keeping its memory", rec->qid,
			    err);
		_hip_gpu_queue_lose(rec);
		return;
	}
	_hip_gpu_queue_unwind(rec);
}

static int
_xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
			struct xnvme_hip_queue **queue)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);
	/* One more entry than asked for: the spec wants room where ordering is not guaranteed */
	uint16_t entries = depth + 1;
	size_t sq_nbytes = (size_t)entries * sizeof(struct nvme_command);
	size_t cq_nbytes = (size_t)entries * sizeof(struct nvme_completion);
	size_t device_pagesize = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	struct nvme_qpair_cuda _qpair = {0};
	struct nvme_qpair served = {0};
	struct _hip_gpu_queue *rec;
	uint64_t region_iova = 0, sq_iova = 0;
	size_t region_offset;
	int wall_clock_khz = 0, dstrd, hostmem;
	void *sq_dev;
	size_t bar0_nbytes = 0;
	void *bar0;
	int err;

	if (!slot) {
		XNVME_DEBUG("FAILED: the controller has no upcie-hip slot");
		return -ENODEV;
	}
	if (!depth || (depth > DEPTH_MAX)) {
		XNVME_DEBUG("FAILED: depth(%u) is not within [1,%zu]", depth, (size_t)DEPTH_MAX);
		return -EINVAL;
	}
	bar0 = _hip_bar0_of(state->ctrlr, &bar0_nbytes);
	if (!bar0 || (bar0_nbytes < XNVME_BE_UPCIE_DOORBELL_OFFSET + (size_t)getpagesize())) {
		XNVME_DEBUG("FAILED: BAR0 is not mapped in this process");
		return -ENOTCONN;
	}
	hostmem = opts & XNVME_QUEUE_SQ_HOSTMEM;
	err = _hip_doorbells_init(slot);
	if (err) {
		XNVME_DEBUG("FAILED: no doorbell mapping the GPU can reach; err(%d)", err);
		return err;
	}
	/* Served: contiguity across GPU pages cannot be checked here */
	if (g_upcie_rte.connection.alive &&
	    ((!hostmem && (sq_nbytes > device_pagesize)) || (cq_nbytes > device_pagesize))) {
		XNVME_DEBUG("FAILED: a served queue of depth(%u) spans GPU pages", depth);
		return -ERANGE;
	}
	/* WallClockRate, not ClockRate: the reap deadline reads wall_clock64() */
	if (hipDeviceGetAttribute(&wall_clock_khz, hipDeviceAttributeWallClockRate,
				  g_upcie_hip_rte.gpu_id) != hipSuccess) {
		XNVME_DEBUG("FAILED: reading hipDeviceAttributeWallClockRate");
		return -EIO;
	}
	if (wall_clock_khz <= 0) {
		/* Seen on an emulated GPU; a guessed rate would give wrong timeouts */
		XNVME_DEBUG(
			"INFO: the GPU reports no wall clock rate; kernels wait without timeout");
		wall_clock_khz = 0;
	}
	dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(bar0));

	rec = _hip_gpu_queue_find(NULL);
	if (!rec) {
		XNVME_DEBUG("FAILED: no room to record another GPU-issued queue");
		return -ENOSPC;
	}
	err = _hip_pool_attach(state, slot);
	if (err) {
		XNVME_DEBUG("FAILED: the queue memory has no address the controller reaches; "
			    "err(%d)",
			    err);
		return err;
	}
	region_offset = (size_t)(rec - g_hip_gpu.queues) * REGION_NBYTES;
	rec->ctrlr = state->ctrlr;
	rec->region = (uint8_t *)g_hip_gpu.pool + region_offset;

	/* Zeroed: an entry with its phase bit set reads as a completion */
	if ((hipMemsetD8((hipDeviceptr_t)rec->region, 0, REGION_NBYTES) != hipSuccess) ||
	    (hipStreamSynchronize(NULL) != hipSuccess)) {
		XNVME_DEBUG("FAILED: zeroing the queue memory");
		(void)hipGetLastError();
		_hip_gpu_queue_unwind(rec);
		return -EIO;
	}
	if (!g_upcie_rte.connection.alive) {
		region_iova = dmamem_va_to_iova(state->dmem, rec->region);
		if ((!hostmem &&
		     !xnvme_be_upcie_hip_iova_contiguous(state->dmem, rec->region, sq_nbytes)) ||
		    !xnvme_be_upcie_hip_iova_contiguous(
			    state->dmem, (uint8_t *)rec->region + CQ_OFFSET, cq_nbytes)) {
			XNVME_DEBUG("FAILED: a queue of depth(%u) is not IOVA-contiguous", depth);
			_hip_gpu_queue_unwind(rec);
			return -ERANGE;
		}
	}
	sq_dev = rec->region;
	sq_iova = region_iova;

	if (g_upcie_rte.connection.alive && hostmem) {
		err = xnvme_be_upcie_cplane_alloc_qpair_at(
			state->ctrlr, slot->qpool_reg_offset, NVME_CPLANE_QUEUE_IN_HEAP,
			region_offset + CQ_OFFSET, entries, &served, NULL);
		if (!err) {
			rec->qid = served.qid;
			rec->hsq = served.sq;
			rec->hsq_nbytes = (sq_nbytes + 4095) & ~(size_t)4095;
			rec->hsq_rpool = served.rpool;
			rec->hsq_served = 1;
			err = _hip_host_sq_register(rec, &sq_dev);
			if (err) {
				rec->hsq = NULL;
				_hip_gpu_queue_release(dev, state, rec);
				return err;
			}
		}
	} else if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_cplane_alloc_qpair_at(
			state->ctrlr, slot->qpool_reg_offset, region_offset,
			region_offset + CQ_OFFSET, entries, NULL, &rec->qid);
	} else {
		if (hostmem) {
			err = _hip_host_sq_alloc(rec, sq_nbytes, &sq_dev, &sq_iova);
		}
		if (!err) {
			err = xnvme_be_upcie_ctrlr_qpair_create_at(
				dev, sq_iova, region_iova + CQ_OFFSET, entries, &rec->qid);
		}
	}
	if (err) {
		XNVME_DEBUG("FAILED: creating the queue; err(%d)", err);
		_hip_gpu_queue_unwind(rec);
		return _hip_not_doorbell_err(err);
	}

	/* The GPU reaches only the doorbell page registered with it */
	if ((rec->qid > UINT16_MAX) ||
	    ((((size_t)(2 * rec->qid + 1)) << (2 + dstrd)) + 4 > (size_t)getpagesize())) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the page", rec->qid);
		_hip_gpu_queue_release(dev, state, rec);
		return -EPROTO;
	}
	_qpair.sqdb = (uint8_t *)slot->db_dev + ((2 * rec->qid) << (2 + dstrd));
	_qpair.cqdb = (uint8_t *)slot->db_dev + ((2 * rec->qid + 1) << (2 + dstrd));
	_qpair.sq = sq_dev;
	_qpair.cq = (uint8_t *)rec->region + CQ_OFFSET;
	_qpair.qid = (uint16_t)rec->qid;
	_qpair.depth = entries;
	_qpair.phase = 1;
	_qpair.timeout_ms = state->ctrlr->ctrl->base.timeout_ms;
	_qpair.clocks_per_ms = (uint64_t)wall_clock_khz;

	rec->queue = (struct xnvme_hip_queue *)((uint8_t *)rec->region + QPAIR_OFFSET);
	if (hipMemcpy(rec->queue, &_qpair, sizeof(_qpair), hipMemcpyHostToDevice) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemcpy(host QP -> device QP)");
		_hip_gpu_queue_release(dev, state, rec);
		return -EIO;
	}

	*queue = rec->queue;

	return 0;
}

/* Changed under xnvme_lock() */
static int g_hip_gpu_nqueues;

int
xnvme_be_upcie_hip_gpu_nqueues(void)
{
	return g_hip_gpu_nqueues;
}

/* The queues are on the GPU of the runtime, whichever device the calling thread has current */
static int
_hip_device_enter(int *prev)
{
	if (hipGetDevice(prev) != hipSuccess) {
		return -EIO;
	}
	if ((*prev != g_upcie_hip_rte.gpu_id) &&
	    (hipSetDevice(g_upcie_hip_rte.gpu_id) != hipSuccess)) {
		return -EIO;
	}

	return 0;
}

static void
_hip_device_leave(int prev)
{
	if (prev != g_upcie_hip_rte.gpu_id) {
		hipSetDevice(prev);
	}
}

int
xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
		       struct xnvme_hip_queue **queue)
{
	int err, prev;

	xnvme_lock();
	if (!g_upcie_hip_rte.is_initialized) {
		XNVME_DEBUG("FAILED: no upcie-hip device is open");
		xnvme_unlock();
		return -ENOTCONN;
	}
	/* Creating and destroying the queue synchronise the device, which a resident mirror
	 * kernel never lets idle */
	if (xnvme_be_upcie_hip_cqmirror_nactive()) {
		XNVME_DEBUG("FAILED: a XNVME_QUEUE_P2P_CQ_MIRROR queue is open");
		xnvme_unlock();
		return -EBUSY;
	}
	if (_hip_device_enter(&prev)) {
		XNVME_DEBUG("FAILED: making GPU(%d) current", g_upcie_hip_rte.gpu_id);
		xnvme_unlock();
		return -EIO;
	}
	err = _xnvme_hip_queue_create(dev, depth, opts, queue);
	if (!err) {
		++g_hip_gpu_nqueues;
	}
	_hip_device_leave(prev);
	xnvme_unlock();

	return err;
}

void
xnvme_hip_queue_destroy(struct xnvme_dev *dev, struct xnvme_hip_queue *queue)
{
	struct xnvme_be_upcie_state *state;
	struct _hip_gpu_queue *rec;
	int prev;

	xnvme_lock();
	if (!g_upcie_hip_rte.is_initialized) {
		XNVME_DEBUG("FAILED: no upcie-hip runtime to destroy the queue in");
		xnvme_unlock();
		return;
	}
	state = &xnvme_be_state(dev)->upcie_state;
	if (_hip_device_enter(&prev)) {
		XNVME_DEBUG("FAILED: making GPU(%d) current", g_upcie_hip_rte.gpu_id);
		xnvme_unlock();
		return;
	}

	rec = _hip_gpu_queue_find(queue);
	if (!queue || !rec) {
		XNVME_DEBUG("FAILED: not a queue of xnvme_hip_queue_create()");
		_hip_device_leave(prev);
		xnvme_unlock();
		return;
	}
	if (rec->ctrlr != state->ctrlr) {
		XNVME_DEBUG("FAILED: the queue is not on the controller of dev");
		_hip_device_leave(prev);
		xnvme_unlock();
		return;
	}
	_hip_gpu_queue_release(dev, state, rec);
	--g_hip_gpu_nqueues;
	_hip_device_leave(prev);
	xnvme_unlock();
}

void
xnvme_be_upcie_hip_gpu_dev_term(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int prev, entered;

	entered = !_hip_device_enter(&prev);
	if (!entered) {
		XNVME_DEBUG("FAILED: making GPU(%d) current; keeping the memory of its queues",
			    g_upcie_hip_rte.gpu_id);
	}
	for (size_t i = 0; i < NQUEUES; ++i) {
		struct _hip_gpu_queue *rec = &g_hip_gpu.queues[i];

		if (rec->ctrlr != state->ctrlr || !rec->queue) {
			continue;
		}
		if (entered) {
			_hip_gpu_queue_release(dev, state, rec);
		} else {
			_hip_gpu_queue_lose(rec);
		}
		--g_hip_gpu_nqueues;
	}
	if (entered) {
		_hip_device_leave(prev);
	}
}

void
xnvme_be_upcie_hip_gpu_ctrlr_term(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	for (size_t i = 0; i < NQUEUES; ++i) {
		struct _hip_gpu_queue *rec = &g_hip_gpu.queues[i];
		int err;

		if ((rec->ctrlr != ctrlr) || rec->lost) {
			continue;
		}
		if (rec->queue) {
			--g_hip_gpu_nqueues;
		}
		/* The server keeps a client's queue pairs until they are freed or the client
		 * disconnects, which closing one of its controllers does not do */
		if (g_upcie_rte.connection.alive && rec->queue) {
			err = xnvme_be_upcie_cplane_free_qpair_at(ctrlr, rec->qid);
			if (err) {
				XNVME_DEBUG(
					"FAILED: deleting qid(%u); err(%d), keeping its memory",
					rec->qid, err);
				_hip_gpu_queue_lose(rec);
				continue;
			}
		}
		/* Without a server, closing the controller resets it, which ends its queues */
		_hip_gpu_queue_unwind(rec);
	}
}

/*
 * Runs before the controllers are closed, so the region and SQ of a lost queue are not freed: the
 * pool is dropped without hipFree(), and a later queue gets a new pool. The SQ is unregistered
 * from HIP all the same, as the controller reaches it by its IOVA.
 */
void
xnvme_be_upcie_hip_gpu_term(void)
{
	int lost = 0;

	for (size_t i = 0; i < NQUEUES; ++i) {
		struct _hip_gpu_queue *rec = &g_hip_gpu.queues[i];

		if (rec->lost) {
			lost = 1;
			if (rec->hsq && rec->hsq_registered) {
				hipHostUnregister(rec->hsq);
			}
			free(rec->hsq_rpool);
		} else {
			_hip_host_sq_free(rec);
		}
		memset(rec, 0, sizeof(*rec));
	}
	/* Called after the HIP dmem dropped its registrations, or before it does, which keeps the
	 * buffer object alive behind the dma-buf until then */
	if (g_hip_gpu.pool && !lost) {
		hipFree(g_hip_gpu.pool);
	}
	g_hip_gpu.pool = NULL;
	g_hip_gpu.pool_dmem = 0;
	g_hip_gpu_nqueues = 0;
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
