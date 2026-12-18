// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <unistd.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <xnvme_dev.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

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

/*
 * A zeroed ring in VRAM: the reap loop takes an entry with its phase bit set as done. Not
 * hipmem_dma_alloc_array(), whose elements must fit a 4 KiB device page; contiguity is checked
 * by the caller instead
 */
static void *
_hip_ring_alloc(size_t nbytes)
{
	void *ring = hipmem_dma_malloc(&g_upcie_hip_rte.hip_heap, nbytes);

	if (!ring) {
		XNVME_DEBUG("FAILED: hipmem_dma_malloc(%zu); errno(%d)", nbytes, errno);
		return NULL;
	}
	if (hipMemset(ring, 0, nbytes) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemset(ring)");
		hipmem_dma_free(&g_upcie_hip_rte.hip_heap, ring);
		return NULL;
	}

	return ring;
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

static void
_hip_qpair_release(struct xnvme_dev *dev, struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid)
{
	if (g_upcie_rte.connection.alive) {
		xnvme_be_upcie_cplane_free_qpair_at(ctrlr, qid);
	} else {
		xnvme_be_upcie_ctrlr_qpair_delete_id(dev, qid);
	}
}

static void
_hip_qpair_unwind(struct xnvme_hip_queue *queue, void *sq, void *cq)
{
	if (sq) {
		hipmem_dma_free(&g_upcie_hip_rte.hip_heap, sq);
	}
	if (cq) {
		hipmem_dma_free(&g_upcie_hip_rte.hip_heap, cq);
	}
	hipFree(queue);
}

static int
_xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, struct xnvme_hip_queue **queue)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);
	/* One more entry than asked for: the spec wants room where ordering is not guaranteed */
	size_t sq_nbytes = (size_t)(depth + 1) * sizeof(struct nvme_command);
	size_t cq_nbytes = (size_t)(depth + 1) * sizeof(struct nvme_completion);
	uint64_t heap_base = g_upcie_hip_rte.hip_heap.vaddr;
	struct nvme_qpair_cuda _qpair = {0};
	struct xnvme_hip_queue *qpair;
	int wall_clock_khz = 0, dstrd;
	uint32_t qid = 0;
	int err;

	if (!slot) {
		XNVME_DEBUG("FAILED: the controller has no upcie-hip slot");
		return -ENODEV;
	}
	err = _hip_doorbells_init(slot);
	if (err) {
		XNVME_DEBUG("FAILED: no doorbell mapping the GPU can reach; err(%d)", err);
		return err;
	}
	/* Served: contiguity across GPU pages cannot be checked here */
	if (g_upcie_rte.connection.alive &&
	    (sq_nbytes > (size_t)g_upcie_hip_rte.hip_config.device_pagesize)) {
		XNVME_DEBUG("FAILED: served SQ of depth(%u) spans GPU pages", depth);
		return -ERANGE;
	}

	if (hipMalloc((void **)&qpair, sizeof(*qpair)) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMalloc(qpair)");
		return -ENOMEM;
	}
	_qpair.sq = _hip_ring_alloc(sq_nbytes);
	_qpair.cq = _qpair.sq ? _hip_ring_alloc(cq_nbytes) : NULL;
	if (!_qpair.sq || !_qpair.cq) {
		_hip_qpair_unwind(qpair, _qpair.sq, _qpair.cq);
		return -ENOMEM;
	}

	if (g_upcie_rte.connection.alive) {
		if (!slot->reg_offset) {
			XNVME_DEBUG("FAILED: device heap not registered with the server");
			err = -ENOTCONN;
		} else {
			err = xnvme_be_upcie_cplane_alloc_qpair_at(
				state->ctrlr, slot->reg_offset,
				(uint64_t)(uintptr_t)_qpair.sq - heap_base,
				(uint64_t)(uintptr_t)_qpair.cq - heap_base, depth + 1, NULL, &qid);
		}
	} else if (!_hip_iova_contiguous(state->dmem, _qpair.sq, sq_nbytes) ||
		   !_hip_iova_contiguous(state->dmem, _qpair.cq, cq_nbytes)) {
		XNVME_DEBUG("FAILED: a ring of depth(%u) is not IOVA-contiguous", depth);
		err = -ERANGE;
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_create_at(
			dev, dmamem_va_to_iova(state->dmem, _qpair.sq),
			dmamem_va_to_iova(state->dmem, _qpair.cq), depth + 1, &qid);
	}
	if (err) {
		XNVME_DEBUG("FAILED: creating the queue; err(%d)", err);
		_hip_qpair_unwind(qpair, _qpair.sq, _qpair.cq);
		return err;
	}

	dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(slot->db_bar0));
	/* The GPU reaches only the doorbell page registered with it */
	if ((qid > UINT16_MAX) ||
	    ((((size_t)(2 * qid + 1)) << (2 + dstrd)) + 4 > (size_t)getpagesize())) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the page", qid);
		err = -EPROTO;
		goto release;
	}
	_qpair.sqdb = (uint8_t *)slot->db_dev + ((2 * qid) << (2 + dstrd));
	_qpair.cqdb = (uint8_t *)slot->db_dev + ((2 * qid + 1) << (2 + dstrd));
	_qpair.qid = (uint16_t)qid;
	_qpair.depth = depth + 1;
	_qpair.phase = 1;
	_qpair.timeout_ms = state->ctrlr->ctrl->base.timeout_ms;

	/* WallClockRate, not ClockRate: the reap deadline reads wall_clock64() */
	if (hipDeviceGetAttribute(&wall_clock_khz, hipDeviceAttributeWallClockRate,
				  g_upcie_hip_rte.gpu_id) != hipSuccess) {
		XNVME_DEBUG("FAILED: reading hipDeviceAttributeWallClockRate");
		err = -EIO;
		goto release;
	}
	_qpair.clocks_per_ms = (uint64_t)wall_clock_khz;

	if (hipMemcpy(qpair, &_qpair, sizeof(_qpair), hipMemcpyHostToDevice) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemcpy(host QP -> device QP)");
		err = -EIO;
		goto release;
	}

	*queue = qpair;
	return 0;

release:
	_hip_qpair_release(dev, state->ctrlr, qid);
	_hip_qpair_unwind(qpair, _qpair.sq, _qpair.cq);
	return err;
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
	struct nvme_qpair_cuda qpair = {0};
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

	/* Without the queue's description, freeing memory the device may still use is worse
	 * than leaking it */
	if (hipMemcpy(&qpair, queue, sizeof(qpair), hipMemcpyDeviceToHost) != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemcpy(device QP -> host QP)");
		_hip_device_leave(prev);
		xnvme_unlock();
		return;
	}
	_hip_qpair_release(dev, state->ctrlr, qpair.qid);
	_hip_qpair_unwind(queue, qpair.sq, qpair.cq);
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
