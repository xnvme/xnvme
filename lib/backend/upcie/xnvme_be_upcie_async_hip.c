// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <unistd.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <xnvme_be_nosys.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>

/* Registers the pool of the mirrored CQs with the server, once for each controller */
static int
_cqpool_register(struct xnvme_be_upcie_state *state, struct xnvme_be_upcie_hip_ctrlr *slot,
		 void *pool)
{
	const size_t page = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	const struct hostmem_shared_desc *desc = NULL;
	int dmabuf_fd = -1;
	hipError_t res;
	int err;

	if (slot->cqpool_reg_offset) {
		return 0;
	}
	/* Only on a pool aligned to the GPU page does a CQ of at most one page lie in one page */
	if ((uintptr_t)pool & (page - 1)) {
		XNVME_DEBUG("FAILED: pool(%p) is not aligned to the GPU page(%zu)", pool, page);
		return -EINVAL;
	}
	res = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)pool,
					     XNVME_BE_UPCIE_HIP_CQMIRROR_POOL_NBYTES,
					     hipMemRangeHandleTypeDmaBufFd, 0);
	if (res != hipSuccess) {
		XNVME_DEBUG("FAILED: hipMemGetHandleForAddressRange(pool); res(%d)", res);
		(void)hipGetLastError();
		return -EIO;
	}
	err = xnvme_be_upcie_cplane_register_client_mem(
		state->ctrlr, dmabuf_fd, XNVME_BE_UPCIE_HIP_CQMIRROR_POOL_NBYTES, (uint32_t)page,
		&desc, &slot->cqpool_reg_offset);
	close(dmabuf_fd);
	if (err) {
		XNVME_DEBUG("FAILED: registering the pool with the server; err(%d)", err);
		slot->cqpool_reg_offset = 0;
	}

	return err;
}

static int
_queue_init_served(struct xnvme_queue *queue)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);
	struct dmamem *host = &g_upcie_rte.mem.dmem;
	uint16_t depth = queue->base.capacity + 1;
	void *pool;
	int err;

	if (!slot) {
		XNVME_DEBUG("FAILED: the controller has no upcie-hip slot");
		return -ENODEV;
	}
	upcie_queue->cq_gpu = xnvme_be_upcie_hip_cqmirror_cq_alloc();
	if (!upcie_queue->cq_gpu) {
		XNVME_DEBUG("FAILED: allocating GPU memory for the CQ; errno(%d)", errno);
		return -errno;
	}
	pool = xnvme_be_upcie_hip_cqmirror_pool();

	err = _cqpool_register(state, slot, pool);
	if (err) {
		goto release_cq;
	}

	err = xnvme_be_upcie_cplane_alloc_qpair_at(
		state->ctrlr, slot->cqpool_reg_offset, NVME_CPLANE_QUEUE_IN_HEAP,
		(uint64_t)((uint8_t *)upcie_queue->cq_gpu - (uint8_t *)pool), depth,
		&upcie_queue->qpair, NULL);
	if (err) {
		XNVME_DEBUG("FAILED: asking for a queue of %u with its CQ here; err(%d)", depth,
			    err);
		goto release_cq;
	}

	err = xnvme_be_upcie_hip_cqmirror_attach(host->cpu_va, host->size, upcie_queue->cq_gpu,
						 upcie_queue->qpair.cq, depth);
	if (err < 0) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_hip_cqmirror_attach(); err(%d)", err);
		xnvme_be_upcie_cplane_free_qpair(state->ctrlr, &upcie_queue->qpair);
		goto release_cq;
	}
	upcie_queue->cqmirror_slot = err;

	return 0;

release_cq:
	xnvme_be_upcie_hip_cqmirror_cq_release(upcie_queue->cq_gpu);
	upcie_queue->cq_gpu = NULL;

	return err;
}

int
xnvme_be_upcie_hip_queue_init(struct xnvme_queue *queue, int opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	struct dmamem *host = &g_upcie_rte.mem.dmem;
	uint16_t depth = queue->base.capacity + 1;
	size_t nbytes = (size_t)depth * sizeof(struct nvme_completion);
	uint64_t cq_iova;
	int err;

	if (!(opts & XNVME_QUEUE_P2P_CQ_MIRROR)) {
		return xnvme_be_upcie_queue_init(queue, opts);
	}
	if (nbytes > XNVME_BE_UPCIE_HIP_CQMIRROR_CQ_NBYTES) {
		XNVME_DEBUG("FAILED: a CQ of %u entries exceeds its region", depth);
		return -EINVAL;
	}
	/* A GPU-issued queue synchronises the device, which a resident kernel never lets idle */
	if (xnvme_be_upcie_hip_gpu_nqueues()) {
		XNVME_DEBUG("FAILED: a GPU-issued queue is open");
		return -EBUSY;
	}
	if (g_upcie_rte.connection.alive) {
		return _queue_init_served(queue);
	}

	upcie_queue->cq_gpu = xnvme_be_upcie_hip_cqmirror_cq_alloc();
	if (!upcie_queue->cq_gpu) {
		XNVME_DEBUG("FAILED: allocating GPU memory for the CQ; errno(%d)", errno);
		return -errno;
	}

	if (!g_upcie_hip_rte.cqpool_dmem) {
		err = xnvme_be_upcie_dmamem_map(state->dmem, xnvme_be_upcie_hip_cqmirror_pool(),
						XNVME_BE_UPCIE_HIP_CQMIRROR_POOL_NBYTES, NULL);
		if (err) {
			XNVME_DEBUG("FAILED: the CQs have no address the controller can reach; "
				    "err(%d)",
				    err);
			goto release_cq;
		}
		g_upcie_hip_rte.cqpool_dmem = 1;
	}
	if (!xnvme_be_upcie_hip_iova_contiguous(state->dmem, upcie_queue->cq_gpu, nbytes)) {
		XNVME_DEBUG("FAILED: a CQ of %u entries is not IOVA-contiguous", depth);
		err = -ERANGE;
		goto release_cq;
	}
	cq_iova = dmamem_va_to_iova(state->dmem, upcie_queue->cq_gpu);

	err = nvme_controller_create_io_qpair_dmamem_cq_iova(
		state->ctrlr->ctrl, &upcie_queue->qpair, depth, &g_upcie_rte.mem.heap,
		&upcie_queue->offsets.sq, &upcie_queue->offsets.cq, &upcie_queue->offsets.prp,
		cq_iova);
	if (err) {
		XNVME_DEBUG("FAILED: creating a queue of %u; err(%d)", depth, err);
		goto release_cq;
	}

	err = xnvme_be_upcie_hip_cqmirror_attach(host->cpu_va, host->size, upcie_queue->cq_gpu,
						 upcie_queue->qpair.cq, depth);
	if (err < 0) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_hip_cqmirror_attach(); err(%d)", err);
		goto delete_qpair;
	}
	upcie_queue->cqmirror_slot = err;

	return 0;

delete_qpair:
	nvme_controller_delete_io_qpair_dmamem(state->ctrlr->ctrl, &upcie_queue->qpair,
					       &g_upcie_rte.mem.heap, upcie_queue->offsets.sq,
					       upcie_queue->offsets.cq, upcie_queue->offsets.prp);
release_cq:
	xnvme_be_upcie_hip_cqmirror_cq_release(upcie_queue->cq_gpu);
	upcie_queue->cq_gpu = NULL;

	return err;
}

int
xnvme_be_upcie_hip_queue_term(struct xnvme_queue *queue)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	int err;

	if (!upcie_queue->cq_gpu) {
		return xnvme_be_upcie_queue_term(queue);
	}

	/* The wavefront first, so nothing reads the CQ after the controller lets go; the memory
	 * last, since a failed delete keeps it */
	xnvme_be_upcie_hip_cqmirror_detach(upcie_queue->cqmirror_slot);
	if (g_upcie_rte.connection.alive) {
#ifdef XNVME_DEBUG_ENABLED
		uint32_t qid = upcie_queue->qpair.qid;
#endif

		/* Not confirmed deleted: the region stays out of the pool */
		err = xnvme_be_upcie_cplane_free_qpair(state->ctrlr, &upcie_queue->qpair);
		if (err) {
			XNVME_DEBUG("FAILED: handing back qid %u; err(%d), keeping its GPU memory",
				    qid, err);
			return 0;
		}
		xnvme_be_upcie_hip_cqmirror_cq_release(upcie_queue->cq_gpu);
		upcie_queue->cq_gpu = NULL;

		return 0;
	}
	err = nvme_controller_delete_io_qpair_dmamem(
		state->ctrlr->ctrl, &upcie_queue->qpair, &g_upcie_rte.mem.heap,
		upcie_queue->offsets.sq, upcie_queue->offsets.cq, upcie_queue->offsets.prp);
	if (err) {
		XNVME_DEBUG("FAILED: deleting qid %u; err(%d), keeping its GPU memory too",
			    upcie_queue->qpair.qid, err);
		return 0;
	}
	xnvme_be_upcie_hip_cqmirror_cq_release(upcie_queue->cq_gpu);
	upcie_queue->cq_gpu = NULL;

	return 0;
}

struct xnvme_be_async g_xnvme_be_upcie_async_hip = {
	.id = "upcie-hip",
	.cmd_io = xnvme_be_upcie_async_cmd_io,
	.cmd_iov = xnvme_be_upcie_async_cmd_iov,
	.poke = xnvme_be_upcie_queue_poke,
	.reap = xnvme_be_upcie_queue_reap,
	.wait = xnvme_be_nosys_queue_wait,
	.init = xnvme_be_upcie_hip_queue_init,
	.term = xnvme_be_upcie_hip_queue_term,
	.get_completion_fd = xnvme_be_nosys_queue_get_completion_fd,
};

#endif
