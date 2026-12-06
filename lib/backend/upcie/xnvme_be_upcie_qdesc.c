// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <string.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <unistd.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_state.h>
#include <stdlib.h>
#include <xnvme_lock.h>
#include <xnvme_queue.h>

#define QDESC_DB_NBYTES 4096

static int
_qdesc_dev_check(struct xnvme_dev *dev)
{
	if (!dev || strcmp(dev->be.attr.name, "upcie")) {
		return -ENOSYS;
	}
	if (g_upcie_rte.connection.alive) {
		XNVME_DEBUG("FAILED: the controller is served by another process");
		return -ENOTSUP;
	}

	return 0;
}

static int
_xnvme_queue_desc_doorbells(struct xnvme_dev *dev, size_t *nbytes)
{
	struct xnvme_be_upcie_state *state;
	int err, fd;

	err = _qdesc_dev_check(dev);
	if (err) {
		return err;
	}
	if (g_upcie_rte.mode != XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		XNVME_DEBUG("FAILED: the controller is not attached through a vfio-pci cdev");
		return -ENOTSUP;
	}
	state = &xnvme_be_state(dev)->upcie_state;

	fd = vfio_device_bar_export_dmabuf(state->ctrlr->ctrl->dev.device_fd,
					   VFIO_PCI_BAR0_REGION_INDEX,
					   XNVME_BE_UPCIE_DOORBELL_OFFSET, QDESC_DB_NBYTES);
	if (fd < 0) {
		XNVME_DEBUG("FAILED: vfio_device_bar_export_dmabuf(); err(%d)", fd);
		return fd;
	}
	if (nbytes) {
		*nbytes = QDESC_DB_NBYTES;
	}

	return fd;
}

int
xnvme_queue_desc_doorbells(struct xnvme_dev *dev, size_t *nbytes)
{
	int ret;

	xnvme_lock();
	ret = _xnvme_queue_desc_doorbells(dev, nbytes);
	xnvme_unlock();

	return ret;
}

static int
_xnvme_queue_desc_create(struct xnvme_dev *dev, void *sq, void *cq, uint32_t depth,
			 struct xnvme_queue_desc *desc)
{
	struct xnvme_be_upcie_state *state;
	uint64_t cap, sq_iova, cq_iova;
	uint32_t qid = 0, sqdb, cqdb;
	int dstrd, err;

	err = _qdesc_dev_check(dev);
	if (err) {
		return err;
	}
	if (!desc || ((uintptr_t)sq & 0xFFF) || ((uintptr_t)cq & 0xFFF)) {
		return -EINVAL;
	}
	state = &xnvme_be_state(dev)->upcie_state;
	cap = nvme_mmio_cap_read(state->ctrlr->ctrl->dev.func.bars[0].region);
	if ((depth < 2) || (depth - 1 > nvme_reg_cap_get_mqes(cap))) {
		XNVME_DEBUG("FAILED: depth(%u) outside [2, %u]", depth,
			    (unsigned)nvme_reg_cap_get_mqes(cap) + 1);
		return -ERANGE;
	}

	err = xnvme_be_upcie_mem_iova_contiguous(sq, (size_t)depth * 64, &sq_iova);
	if (err) {
		XNVME_DEBUG("FAILED: the submission queue; err(%d)", err);
		return err;
	}
	err = xnvme_be_upcie_mem_iova_contiguous(cq, (size_t)depth * 16, &cq_iova);
	if (err) {
		XNVME_DEBUG("FAILED: the completion queue; err(%d)", err);
		return err;
	}

	err = xnvme_be_upcie_ctrlr_qpair_create_at(dev, sq_iova, cq_iova, (uint16_t)depth, &qid);
	if (err) {
		return err;
	}

	dstrd = nvme_reg_cap_get_dstrd(cap);
	sqdb = (2 * qid) << (2 + dstrd);
	cqdb = (2 * qid + 1) << (2 + dstrd);
	if (cqdb + 4 > QDESC_DB_NBYTES) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the exported page", qid);
		xnvme_be_upcie_ctrlr_qpair_delete_id(dev, qid);
		return -EPROTO;
	}

	memset(desc, 0, sizeof(*desc));
	desc->qid = qid;
	desc->depth = depth;
	desc->sqdb = sqdb;
	desc->cqdb = cqdb;
	desc->phase = 1;

	return 0;
}

int
xnvme_queue_desc_create(struct xnvme_dev *dev, void *sq, void *cq, uint32_t depth,
			struct xnvme_queue_desc *desc)
{
	int err;

	xnvme_lock();
	err = _xnvme_queue_desc_create(dev, sq, cq, depth, desc);
	xnvme_unlock();

	return err;
}

int
xnvme_queue_desc_delete(struct xnvme_dev *dev, const struct xnvme_queue_desc *desc)
{
	int err;

	if (!desc || !desc->qid) {
		return -EINVAL;
	}

	xnvme_lock();
	err = _qdesc_dev_check(dev);
	if (!err) {
		err = xnvme_be_upcie_ctrlr_qpair_delete_id(dev, desc->qid);
	}
	xnvme_unlock();

	return err;
}

int
xnvme_be_upcie_queue_init_placed(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	uint16_t depth = queue->base.capacity + 1;
	uint64_t sq_iova = 0, cq_iova = 0;
	int err;

	err = _qdesc_dev_check(queue->base.dev);
	if (err) {
		return err;
	}
	if (((uintptr_t)opts->sq & 0xFFF) || ((uintptr_t)opts->cq & 0xFFF) ||
	    ((uintptr_t)opts->cq_mirror & 0xFFF)) {
		XNVME_DEBUG("FAILED: a queue off a 4096-byte boundary");
		return -EINVAL;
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

	err = xnvme_be_upcie_qpair_create(state->ctrlr->ctrl, &upcie_queue->qpair, depth,
					  &upcie_queue->offsets.sq, &upcie_queue->offsets.cq,
					  &upcie_queue->offsets.prp, sq_iova, cq_iova);
	if (err) {
		XNVME_DEBUG("FAILED: creating a queue of %u; err(%d)", depth, err);
		return err;
	}
	/* The heap's queues stay allocated, for the delete to hand back, and are never used */
	if (opts->sq) {
		upcie_queue->qpair.sq = opts->sq;
	}
	if (opts->cq) {
		upcie_queue->qpair.cq = opts->cq_mirror ? opts->cq_mirror : opts->cq;
	}

	return 0;
}

#else

int
xnvme_queue_desc_doorbells(struct xnvme_dev *XNVME_UNUSED(dev), size_t *XNVME_UNUSED(nbytes))
{
	return -ENOSYS;
}

int
xnvme_queue_desc_create(struct xnvme_dev *XNVME_UNUSED(dev), void *XNVME_UNUSED(sq),
			void *XNVME_UNUSED(cq), uint32_t XNVME_UNUSED(depth),
			struct xnvme_queue_desc *XNVME_UNUSED(desc))
{
	return -ENOSYS;
}

int
xnvme_queue_desc_delete(struct xnvme_dev *XNVME_UNUSED(dev),
			const struct xnvme_queue_desc *XNVME_UNUSED(desc))
{
	return -ENOSYS;
}

#endif
