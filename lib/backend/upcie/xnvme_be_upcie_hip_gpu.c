// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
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
 * A queue lies in one uncached region of the CQ mirror's pool: the GPU caches memory from
 * hipMalloc(), and the controller reads and writes the queues behind those caches. The SQ is at
 * the start of the region, the CQ at its middle, and the struct the kernel drives in its last
 * bytes.
 */
#define REGION_NBYTES XNVME_BE_UPCIE_HIP_CQMIRROR_CQ_NBYTES
#define CQ_OFFSET (REGION_NBYTES / 2)
#define QPAIR_OFFSET (REGION_NBYTES - sizeof(struct xnvme_hip_queue))
#define DEPTH_MAX ((CQ_OFFSET / sizeof(struct nvme_command)) - 1)
#define NQUEUES XNVME_BE_UPCIE_HIP_CQMIRROR_NSLOTS

struct _hip_gpu_queue {
	struct xnvme_hip_queue *queue; ///< NULL when the record is free
	void *region;
	uint64_t reg_offset; ///< Served: the region's registration with the server
	uint32_t qid;
};

/* Changed under xnvme_lock() */
static struct _hip_gpu_queue g_hip_gpu_queues[NQUEUES];

static struct _hip_gpu_queue *
_hip_gpu_queue_find(struct xnvme_hip_queue *queue)
{
	for (size_t i = 0; i < NQUEUES; ++i) {
		if (g_hip_gpu_queues[i].queue == queue) {
			return &g_hip_gpu_queues[i];
		}
	}

	return NULL;
}

/* Registers the doorbell page of BAR0 with HIP once per controller, so a kernel can store
 * to the doorbells */
static int
_hip_doorbells_init(struct xnvme_be_upcie_hip_ctrlr *slot)
{
	struct xnvme_be_upcie_ctrlr *ctrlr = slot->ctrlr;
	void *bar0 = g_upcie_rte.connection.alive ? ctrlr->bar0 : ctrlr->ctrl->func.bars[0].region;
	size_t nbytes =
		g_upcie_rte.connection.alive ? ctrlr->bar0_nbytes : ctrlr->ctrl->func.bars[0].size;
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
		return -ENOTSUP;
	}
	slot->db_registered = (herr == hipSuccess);

	herr = hipHostGetDevicePointer(&slot->db_dev, page, 0);
	if (herr != hipSuccess) {
		XNVME_DEBUG("FAILED: hipHostGetDevicePointer(doorbells); hipError_t(%d)", herr);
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

/* Gives the region an address the controller reaches: a mapping here, or a registration with
 * the server */
static int
_hip_region_attach(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec,
		   uint64_t *region_iova)
{
	const struct hostmem_shared_desc *desc = NULL;
	int dmabuf_fd = -1;
	hipError_t herr;
	int err;

	if (!g_upcie_rte.connection.alive) {
		return xnvme_be_upcie_dmamem_map(state->dmem, rec->region, REGION_NBYTES,
						 region_iova);
	}

	herr = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)rec->region,
					      REGION_NBYTES, hipMemRangeHandleTypeDmaBufFd, 0);
	if (herr != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemGetHandleForAddressRange(region); hipError_t(%d)",
			    herr);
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
_hip_region_detach(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec)
{
	if (!g_upcie_rte.connection.alive) {
		xnvme_be_upcie_dmamem_unmap(state->dmem, rec->region);
	} else if (rec->reg_offset) {
		xnvme_be_upcie_cplane_unregister_client_mem(state->ctrlr, rec->reg_offset);
		rec->reg_offset = 0;
	}
}

static void
_hip_gpu_queue_unwind(struct xnvme_be_upcie_state *state, struct _hip_gpu_queue *rec, int attached)
{
	if (attached) {
		_hip_region_detach(state, rec);
	}
	xnvme_be_upcie_hip_cqmirror_cq_release(rec->region);
	memset(rec, 0, sizeof(*rec));
}

/* The queues are created Physically Contiguous, so check the IOVAs rather than assume */
static int
_hip_iova_contiguous(struct dmamem *dmem, void *va, size_t nbytes)
{
	uint64_t base = dmamem_va_to_iova(dmem, va);

	if (!base) {
		return 0;
	}
	for (size_t off = 4096; off < nbytes; off += 4096) {
		if (dmamem_va_to_iova(dmem, (uint8_t *)va + off) != base + off) {
			return 0;
		}
	}

	return 1;
}

/*
 * Deletes the queue pair at the controller and unwinds the record. A delete that fails leaves the
 * queue memory with the controller, so the region stays attached and out of the pool.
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
		memset(rec, 0, sizeof(*rec));
		return;
	}
	_hip_gpu_queue_unwind(state, rec, 1);
}

static int
_xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, struct xnvme_hip_queue **queue)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);
	/* One more entry than asked for: the spec wants room where ordering is not guaranteed */
	uint16_t entries = depth + 1;
	size_t sq_nbytes = (size_t)entries * sizeof(struct nvme_command);
	size_t cq_nbytes = (size_t)entries * sizeof(struct nvme_completion);
	size_t device_pagesize = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	struct nvme_qpair_cuda _qpair = {0};
	struct _hip_gpu_queue *rec;
	uint64_t region_iova = 0;
	int wall_clock_khz = 0, dstrd;
	int err;

	if (!slot) {
		XNVME_DEBUG("FAILED: the controller has no upcie-hip slot");
		return -ENODEV;
	}
	if (!depth || (depth > DEPTH_MAX)) {
		XNVME_DEBUG("FAILED: depth(%u) is not within [1,%zu]", depth, (size_t)DEPTH_MAX);
		return -EINVAL;
	}
	err = _hip_doorbells_init(slot);
	if (err) {
		XNVME_DEBUG("FAILED: no doorbell mapping the GPU can reach; err(%d)", err);
		return err;
	}
	/* Served: contiguity across GPU pages cannot be checked here */
	if (g_upcie_rte.connection.alive &&
	    ((sq_nbytes > device_pagesize) || (cq_nbytes > device_pagesize))) {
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
	dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(slot->db_bar0));

	rec = _hip_gpu_queue_find(NULL);
	if (!rec) {
		XNVME_DEBUG("FAILED: no room to record another GPU-issued queue");
		return -ENOSPC;
	}

	/* Zeroed: an entry with its phase bit set reads as a completion */
	rec->region = xnvme_be_upcie_hip_cqmirror_cq_alloc();
	if (!rec->region) {
		err = -errno;
		XNVME_DEBUG("FAILED: allocating the queue memory; err(%d)", err);
		memset(rec, 0, sizeof(*rec));
		return err;
	}
	err = _hip_region_attach(state, rec, &region_iova);
	if (err) {
		XNVME_DEBUG("FAILED: the queue memory has no address the controller reaches; "
			    "err(%d)",
			    err);
		_hip_gpu_queue_unwind(state, rec, 0);
		return err;
	}
	if (!g_upcie_rte.connection.alive &&
	    (!_hip_iova_contiguous(state->dmem, rec->region, sq_nbytes) ||
	     !_hip_iova_contiguous(state->dmem, (uint8_t *)rec->region + CQ_OFFSET, cq_nbytes))) {
		XNVME_DEBUG("FAILED: a queue of depth(%u) is not IOVA-contiguous", depth);
		_hip_gpu_queue_unwind(state, rec, 1);
		return -ERANGE;
	}

	if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, rec->reg_offset, 0,
							   CQ_OFFSET, entries, NULL, &rec->qid);
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_create_at(
			dev, region_iova, region_iova + CQ_OFFSET, entries, &rec->qid);
	}
	if (err) {
		XNVME_DEBUG("FAILED: creating the queue; err(%d)", err);
		_hip_gpu_queue_unwind(state, rec, 1);
		return err;
	}

	/* The GPU reaches only the doorbell page registered with it */
	if ((rec->qid > UINT16_MAX) ||
	    ((((size_t)(2 * rec->qid + 1)) << (2 + dstrd)) + 4 > (size_t)getpagesize())) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the page", rec->qid);
		_hip_gpu_queue_release(dev, state, rec);
		return -EPROTO;
	}
	_qpair.sq = rec->region;
	_qpair.cq = (uint8_t *)rec->region + CQ_OFFSET;
	_qpair.sqdb = (uint8_t *)slot->db_dev + ((2 * rec->qid) << (2 + dstrd));
	_qpair.cqdb = (uint8_t *)slot->db_dev + ((2 * rec->qid + 1) << (2 + dstrd));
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

	if (opts & XNVME_QUEUE_SQ_HOSTMEM) {
		XNVME_DEBUG("FAILED: XNVME_QUEUE_SQ_HOSTMEM is not supported");
		return -ENOTSUP;
	}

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
	err = _xnvme_hip_queue_create(dev, depth, queue);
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
	_hip_gpu_queue_release(dev, state, rec);
	--g_hip_gpu_nqueues;
	_hip_device_leave(prev);
	xnvme_unlock();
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
