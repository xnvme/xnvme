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
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>
#include <xnvme_queue.h>

#define DOORBELLS_NBYTES 4096

static struct nvme_controller *
_ctrl(struct xnvme_dev *dev)
{
	return xnvme_be_state(dev)->upcie_state.ctrlr->ctrl;
}

/* This process's mapping of BAR0; a client of a server maps it from the server */
static void *
_bar0(struct xnvme_dev *dev)
{
	return _ctrl(dev)->dev.func.bars[0].region;
}

static uint32_t
_db_stride(uint64_t cap)
{
	return 4U << nvme_reg_cap_get_dstrd(cap);
}

/*
 * The page of doorbells as a dma-buf, which vfio-pci exports from Linux 6.19, or which a server
 * exports over upcie_ipc; -1 where the controller is attached otherwise, is served over
 * nvme_cplane, or nothing is exported
 */
static int
_export_doorbells(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int device_fd, fd, err;

	if (g_upcie_rte.connection.alive && g_upcie_rte.connection.ipc) {
		err = xnvme_be_upcie_ipc_client_doorbells_export(
			state->ctrlr, XNVME_BE_UPCIE_DOORBELL_OFFSET, DOORBELLS_NBYTES, &fd);
		if (err) {
			XNVME_DEBUG("INFO: xnvme_be_upcie_ipc_client_doorbells_export(); err(%d)",
				    err);
			return -1;
		}
		return fd;
	}

	if (g_upcie_rte.connection.alive) {
		return -1;
	}
	switch (g_upcie_rte.mode) {
	case XNVME_BE_UPCIE_MODE_VFIO_CDEV:
	case XNVME_BE_UPCIE_MODE_VFIO_TYPE1:
		device_fd = state->ctrlr->ctrl->dev.device_fd;
		break;
	default:
		return -1;
	}
	fd = vfio_device_bar_export_dmabuf(device_fd, VFIO_PCI_BAR0_REGION_INDEX,
					   XNVME_BE_UPCIE_DOORBELL_OFFSET, DOORBELLS_NBYTES);
	if (fd < 0) {
		XNVME_DEBUG("INFO: vfio_device_bar_export_dmabuf(); err(%d)", fd);
		return -1;
	}

	return fd;
}

/*
 * A pair at the caller's addresses that another device drives; the heap gives it nothing. A
 * client of a server has the server create it, with both queues in one dma-buf registration.
 */
static int
_init_external(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts, uint64_t sq_iova,
	       uint64_t cq_iova)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_dev *dev = queue->base.dev;
	struct xnvme_be_upcie_ctrlr *ctrlr = xnvme_be_state(dev)->upcie_state.ctrlr;
	uint32_t depth = queue->base.capacity + 1, qid = 0, stride;
	uint64_t cap = nvme_mmio_cap_read(_bar0(dev));
	int err;

	if (depth - 1 > nvme_reg_cap_get_mqes(cap)) {
		XNVME_DEBUG("FAILED: depth(%u) above %u", depth,
			    (unsigned)nvme_reg_cap_get_mqes(cap) + 1);
		return -ERANGE;
	}

	if (g_upcie_rte.connection.alive && g_upcie_rte.connection.ipc) {
		struct nvme_ioqpair allocation = {0};

		err = xnvme_be_upcie_ipc_client_qpair_alloc_at(ctrlr, (uint16_t)depth, opts->sq,
							       opts->cq, &allocation);
		qid = allocation.qid;
	} else if (g_upcie_rte.connection.alive) {
		uint64_t sq_desc, cq_desc, sq_offset, cq_offset;

		err = xnvme_be_upcie_served_mem_locate(ctrlr, opts->sq, (size_t)depth * 64,
						       &sq_desc, &sq_offset);
		err = err ? err
			  : xnvme_be_upcie_served_mem_locate(ctrlr, opts->cq, (size_t)depth * 16,
							     &cq_desc, &cq_offset);
		if (err || (sq_desc != cq_desc)) {
			XNVME_DEBUG("FAILED: the queues lie in no one dma-buf registration");
			return err ? err : -ENOTSUP;
		}
		err = xnvme_be_upcie_cplane_alloc_qpair_reg(ctrlr, sq_desc, sq_offset, cq_offset,
							    (uint16_t)depth, NULL, &qid);
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_create_at(dev, sq_iova, cq_iova, (uint16_t)depth,
							   &qid);
	}
	if (err) {
		XNVME_DEBUG("FAILED: creating an external queue of %u; err(%d)", depth, err);
		return err;
	}

	stride = _db_stride(cap);
	if ((2 * qid + 1) * stride + 4 > DOORBELLS_NBYTES) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the first page", qid);
		if (g_upcie_rte.connection.alive) {
			xnvme_be_upcie_cplane_free_qpair_at(ctrlr, qid);
		} else {
			xnvme_be_upcie_ctrlr_qpair_delete_id(dev, qid);
		}
		return -EPROTO;
	}

	upcie_queue->qpair.qid = qid;
	upcie_queue->qpair.depth = (uint16_t)depth;
	upcie_queue->qpair.sq = opts->sq;
	upcie_queue->qpair.cq = opts->cq;
	upcie_queue->qpair.sqdb =
		(char *)_bar0(dev) + XNVME_BE_UPCIE_DOORBELL_OFFSET + 2 * qid * stride;
	upcie_queue->qpair.cqdb =
		(char *)_bar0(dev) + XNVME_BE_UPCIE_DOORBELL_OFFSET + (2 * qid + 1) * stride;
	upcie_queue->doorbells_fd = _export_doorbells(dev);

	return 0;
}

int
xnvme_be_upcie_queue_term_external(struct xnvme_queue *queue)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_dev *dev = queue->base.dev;
	int err;

	if (upcie_queue->doorbells_fd >= 0) {
		close(upcie_queue->doorbells_fd);
		upcie_queue->doorbells_fd = -1;
	}
	if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_cplane_free_qpair_at(xnvme_be_state(dev)->upcie_state.ctrlr,
							  upcie_queue->qpair.qid);
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_delete_id(dev, upcie_queue->qpair.qid);
	}
	memset(&upcie_queue->qpair, 0, sizeof(upcie_queue->qpair));

	return err;
}

int
xnvme_be_upcie_queue_get_info(struct xnvme_queue *queue, struct xnvme_queue_info *info)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_dev *dev = queue->base.dev;
	void *bar0 = _bar0(dev);
	uint32_t qid = upcie_queue->qpair.qid, stride;
	struct pci_addr addr = {0};

	info->regs.cap = nvme_mmio_cap_read(bar0);
	info->regs.vs = mmio_read32(bar0, NVME_REG_VS);
	info->regs.csts = nvme_mmio_csts_read(bar0);

	stride = _db_stride(info->regs.cap);
	info->nvme.qid = qid;
	info->nvme.depth = upcie_queue->qpair.depth;
	info->nvme.sqe_nbytes = 64;
	info->nvme.cqe_nbytes = 16;
	info->nvme.sqdb = 2 * qid * stride;
	info->nvme.cqdb = (2 * qid + 1) * stride;
	info->nvme.phase = 1;
	if (!(queue->base.opts & XNVME_QUEUE_EXTERNAL)) {
		return 0;
	}

	xnvme_be_upcie_mem_describe(upcie_queue->qpair.sq,
				    (size_t)info->nvme.depth * info->nvme.sqe_nbytes, &info->sq);
	xnvme_be_upcie_mem_describe(upcie_queue->qpair.cq,
				    (size_t)info->nvme.depth * info->nvme.cqe_nbytes, &info->cq);
	info->doorbells.kind = XNVME_MEM_KIND_MMIO;
	/* The vfio attach leaves func.addr zero; the URI is the controller's BDF */
	if (!pci_addr_from_text(dev->ident.uri, &addr)) {
		info->doorbells.owner = addr.value;
	}
	info->doorbells.va = (uint64_t)(uintptr_t)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET;
	info->doorbells.nbytes = DOORBELLS_NBYTES;
	info->doorbells.dmabuf_fd = upcie_queue->doorbells_fd;
	/* vfio-pci maps a page of a BAR at its first access, a GPU runtime refuses to register a
	 * page that is not mapped, and a client of a server has written no doorbell yet. A read,
	 * since writing the unchanged tail stopped the new queue on a controller tested. */
	(void)mmio_read32((char *)bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET, info->nvme.sqdb);

	return 0;
}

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
	err = xnvme_be_upcie_cplane_alloc_qpair_reg(state->ctrlr, desc_offset,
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

	upcie_queue->doorbells_fd = -1;
	if (g_upcie_rte.connection.alive) {
		if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
			return _init_external(queue, opts, 0, 0);
		}
		if (g_upcie_rte.connection.ipc) {
			/* The server translates the placement; xNVMe drives the queues it gets
			 * back */
			err = xnvme_be_upcie_cplane_alloc_qpair_at(
				state->ctrlr, &upcie_queue->qpair, depth, opts->sq, opts->cq);
		} else {
			err = _init_placed_served(queue, opts);
		}
		if (err) {
			XNVME_DEBUG("FAILED: creating a placed queue of %u; err(%d)", depth, err);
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

	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return _init_external(queue, opts, sq_iova, cq_iova);
	}

	err = xnvme_be_upcie_qpair_create(state->ctrlr->ctrl, &upcie_queue->qpair, depth,
					  &upcie_queue->offsets.sq, &upcie_queue->offsets.cq,
					  &upcie_queue->offsets.prp, sq_iova, cq_iova);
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
