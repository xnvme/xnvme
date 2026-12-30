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
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>

/* Registers the pool of the mirrored CQs with the server, once */
static int
_cqpool_register(void *pool)
{
	const size_t page = (size_t)g_upcie_hip_rte.hip_config.device_pagesize;
	int dmabuf_fd = -1;
	hipError_t res;
	int err;

	if (g_upcie_hip_rte.cqpool_registered) {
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
	err = xnvme_be_upcie_ipc_client_register(pool, XNVME_BE_UPCIE_HIP_CQMIRROR_POOL_NBYTES,
						 dmabuf_fd);
	close(dmabuf_fd);
	if (err) {
		XNVME_DEBUG("FAILED: registering the pool with the server; err(%d)", err);
		return err;
	}
	g_upcie_hip_rte.cqpool_registered = 1;

	return 0;
}

static int
_queue_init_served(struct xnvme_queue *queue)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	struct dmamem *host = g_upcie_rte.mem.dmem;
	uint16_t depth = queue->base.capacity + 1;
	int err;

	upcie_queue->cq_gpu = xnvme_be_upcie_hip_cqmirror_cq_alloc();
	if (!upcie_queue->cq_gpu) {
		XNVME_DEBUG("FAILED: allocating GPU memory for the CQ; errno(%d)", errno);
		return -errno;
	}

	err = _cqpool_register(xnvme_be_upcie_hip_cqmirror_pool());
	if (err) {
		goto release_cq;
	}

	err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, &upcie_queue->qpair, depth, NULL,
						   upcie_queue->cq_gpu, &upcie_queue->lost_seen);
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
	uint16_t depth = queue->base.capacity + 1;
	size_t nbytes = (size_t)depth * sizeof(struct nvme_completion);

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
	/* Only a client of a server creates queues; the process that serves uses its sync pair */
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}

	return _queue_init_served(queue);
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
	/* Not confirmed deleted: the region stays out of the pool */
	err = xnvme_be_upcie_cplane_free_qpair(state->ctrlr, &upcie_queue->qpair);
	if (err) {
		XNVME_DEBUG("FAILED: handing back qid %u; err(%d), keeping its GPU memory",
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
