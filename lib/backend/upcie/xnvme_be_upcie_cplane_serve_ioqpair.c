// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The I/O queue pairs a server creates and deletes for its clients.
 */
#include <errno.h>

#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <inttypes.h>
#include <string.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve_ioqpair.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

static int
_xnvme_be_upcie_cplane_serve_ioqpair_alloc(struct xnvme_dev *dev, uint16_t depth,
					   struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					   struct nvme_ioqpair *out)
{
	struct xnvme_be_upcie_state *state;
	struct nvme_controller *ctrl;
	int err;

	if (!dev || !held || !out || !depth) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;

	memset(held, 0, sizeof(*held));
	err = nvme_controller_create_io_qpair_dmamem(ctrl, &held->qpair, depth,
						     &g_upcie_rte.mem.heap, &held->offsets.sq,
						     &held->offsets.cq, &held->offsets.prp);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_create_io_qpair_dmamem(); err(%d)", err);
		return err;
	}

	memset(out, 0, sizeof(*out));
	out->sq_offset = held->offsets.sq;
	out->cq_offset = held->offsets.cq;
	out->prp_offset = held->offsets.prp;
	out->qid = held->qpair.qid;
	out->depth = held->qpair.depth;

	return 0;
}

int
xnvme_be_upcie_cplane_serve_ioqpair_alloc(struct xnvme_dev *dev, uint16_t depth,
					  struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					  struct nvme_ioqpair *out)
{
	int err;

	xnvme_lock();
	err = _xnvme_be_upcie_cplane_serve_ioqpair_alloc(dev, depth, held, out);
	xnvme_unlock();

	return err;
}

static int
_xnvme_be_upcie_cplane_serve_ioqpair_free(struct xnvme_dev *dev,
					  struct xnvme_be_upcie_cplane_serve_ioqpair *held)
{
	struct xnvme_be_upcie_state *state;
	struct nvme_controller *ctrl;
	int err;

	if (!dev || !held) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;

	if (held->foreign) {
		err = xnvme_be_upcie_ctrlr_qpair_delete_id(dev, held->qpair.qid);
	} else {
		err = nvme_controller_delete_io_qpair_dmamem(
			ctrl, &held->qpair, &g_upcie_rte.mem.heap, held->offsets.sq,
			held->offsets.cq, held->offsets.prp);
	}
	memset(held, 0, sizeof(*held));

	return err;
}

static int
_xnvme_be_upcie_cplane_serve_ioqpair_alloc_at(struct xnvme_dev *dev, uint64_t sq_addr,
					      uint64_t cq_addr, uint16_t depth,
					      struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					      uint32_t *qid)
{
	int err;

	if (!dev || !held || !qid || !depth) {
		return -EINVAL;
	}

	err = xnvme_be_upcie_ctrlr_qpair_create_at(dev, sq_addr, cq_addr, depth, qid);
	if (err) {
		return err;
	}

	memset(held, 0, sizeof(*held));
	held->foreign = 1;
	held->qpair.qid = (uint16_t)*qid;
	held->qpair.depth = depth;

	return 0;
}

int
xnvme_be_upcie_cplane_serve_ioqpair_alloc_at(struct xnvme_dev *dev, uint64_t sq_addr,
					     uint64_t cq_addr, uint16_t depth,
					     struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					     uint32_t *qid)
{
	int err;

	xnvme_lock();
	err = _xnvme_be_upcie_cplane_serve_ioqpair_alloc_at(dev, sq_addr, cq_addr, depth, held,
							    qid);
	xnvme_unlock();

	return err;
}

static int
_xnvme_be_upcie_cplane_serve_ioqpair_alloc_cq_at(struct xnvme_dev *dev, uint64_t cq_addr,
						 uint16_t depth,
						 struct xnvme_be_upcie_cplane_serve_ioqpair *held,
						 struct nvme_ioqpair *out)
{
	struct xnvme_be_upcie_state *state;
	struct nvme_controller *ctrl;
	int err;

	if (!dev || !held || !out || !depth) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;

	memset(held, 0, sizeof(*held));
	err = nvme_controller_create_io_qpair_dmamem_cq_iova(
		ctrl, &held->qpair, depth, &g_upcie_rte.mem.heap, &held->offsets.sq,
		&held->offsets.cq, &held->offsets.prp, cq_addr);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_controller_create_io_qpair_dmamem_cq_iova(); err(%d)",
			    err);
		return err;
	}

	memset(out, 0, sizeof(*out));
	out->sq_offset = held->offsets.sq;
	out->cq_offset = held->offsets.cq;
	out->prp_offset = held->offsets.prp;
	out->qid = held->qpair.qid;
	out->depth = held->qpair.depth;

	return 0;
}

int
xnvme_be_upcie_cplane_serve_ioqpair_alloc_cq_at(struct xnvme_dev *dev, uint64_t cq_addr,
						uint16_t depth,
						struct xnvme_be_upcie_cplane_serve_ioqpair *held,
						struct nvme_ioqpair *out)
{
	int err;

	xnvme_lock();
	err = _xnvme_be_upcie_cplane_serve_ioqpair_alloc_cq_at(dev, cq_addr, depth, held, out);
	xnvme_unlock();

	return err;
}

int
xnvme_be_upcie_cplane_serve_ioqpair_free(struct xnvme_dev *dev,
					 struct xnvme_be_upcie_cplane_serve_ioqpair *held)
{
	int err;

	xnvme_lock();
	err = _xnvme_be_upcie_cplane_serve_ioqpair_free(dev, held);
	xnvme_unlock();

	return err;
}

#endif /* XNVME_BE_UPCIE_ENABLED */
