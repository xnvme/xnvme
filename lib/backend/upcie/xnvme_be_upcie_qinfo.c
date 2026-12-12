// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_state.h>
#include <xnvme_queue.h>

/* A served controller: the server creates the pair in the registration the CQ lies in */
static int
_init_placed_served(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	uint16_t depth = queue->base.capacity + 1;
	uint64_t desc_offset, cq_offset;
	int err;

	if (opts->sq) {
		XNVME_DEBUG("FAILED: a served controller places no submission queue that xNVMe "
			    "drives");
		return -ENOTSUP;
	}
	err = xnvme_be_upcie_served_mem_locate(state->ctrlr, opts->cq, (size_t)depth * 16,
					       &desc_offset, &cq_offset);
	if (err) {
		return err;
	}
	err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, desc_offset,
						   NVME_CPLANE_QUEUE_IN_HEAP, cq_offset, depth,
						   &upcie_queue->qpair, NULL);
	if (err) {
		XNVME_DEBUG("FAILED: creating a placed queue of %u; err(%d)", depth, err);
		return err;
	}

	return 0;
}

int
xnvme_be_upcie_queue_init_placed(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	uint16_t depth = queue->base.capacity + 1;
	uint64_t sq_iova = 0, cq_iova = 0;
	int err;

	if (((uintptr_t)opts->sq & 0xFFF) || ((uintptr_t)opts->cq & 0xFFF) ||
	    ((uintptr_t)opts->cq_mirror & 0xFFF)) {
		XNVME_DEBUG("FAILED: a queue off a 4096-byte boundary");
		return -EINVAL;
	}

	if (g_upcie_rte.connection.alive) {
		err = _init_placed_served(queue, opts);
		if (err) {
			return err;
		}
		goto placed;
	}

	if (opts->sq) {
		err = xnvme_be_upcie_mem_iova_contiguous(opts->sq, (size_t)depth * 64, &sq_iova);
		if (err) {
			XNVME_DEBUG("FAILED: the submission queue; err(%d)", err);
			return err;
		}
	}
	if (opts->cq) {
		err = xnvme_be_upcie_mem_iova_contiguous(opts->cq, (size_t)depth * 16, &cq_iova);
		if (err) {
			XNVME_DEBUG("FAILED: the completion queue; err(%d)", err);
			return err;
		}
	}

	err = nvme_controller_create_io_qpair_dmamem_at(
		state->ctrlr->ctrl, &upcie_queue->qpair, depth, &g_upcie_rte.mem.heap,
		&upcie_queue->offsets.sq, &upcie_queue->offsets.cq, &upcie_queue->offsets.prp,
		sq_iova, cq_iova);
	if (err) {
		XNVME_DEBUG("FAILED: creating a queue of %u; err(%d)", depth, err);
		return err;
	}

placed:
	/* The heap's queues stay allocated, for the delete to hand back, and are never used */
	if (opts->sq) {
		upcie_queue->qpair.sq = opts->sq;
	}
	if (opts->cq) {
		upcie_queue->qpair.cq = opts->cq_mirror ? opts->cq_mirror : opts->cq;
	}

	return 0;
}

#endif
