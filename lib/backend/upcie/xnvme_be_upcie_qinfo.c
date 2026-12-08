// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <unistd.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>
#include <stdlib.h>
#include <xnvme_lock.h>
#include <xnvme_queue.h>
#include <upcie/upcie_mem.h>

#define DOORBELLS_NBYTES 4096

static int
_dev_check(struct xnvme_dev *dev)
{
	if (!dev || strcmp(dev->be.attr.name, "upcie")) {
		return -ENOSYS;
	}
	return 0;
}

/* The page of doorbells as a dma-buf, which vfio-pci exports through a cdev alone; -1 otherwise */
static int
_export_doorbells(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int fd, err;

	if (g_upcie_rte.connection.alive) {
		err = xnvme_be_upcie_ipc_client_doorbells_export(
			state->ctrlr, XNVME_BE_UPCIE_DOORBELL_OFFSET, DOORBELLS_NBYTES, &fd);
		if (err) {
			XNVME_DEBUG("INFO: xnvme_be_upcie_ipc_client_doorbells_export(); err(%d)",
				    err);
			return -1;
		}
		return fd;
	}

	if (g_upcie_rte.mode != XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		XNVME_DEBUG("INFO: the controller is not attached through a vfio-pci cdev");
		return -1;
	}
	fd = vfio_device_bar_export_dmabuf(state->ctrlr->ctrl->dev.device_fd,
					   VFIO_PCI_BAR0_REGION_INDEX,
					   XNVME_BE_UPCIE_DOORBELL_OFFSET, DOORBELLS_NBYTES);
	if (fd < 0) {
		XNVME_DEBUG("INFO: vfio_device_bar_export_dmabuf(); err(%d)", fd);
		return -1;
	}

	return fd;
}

#define MEM_INFO_OFFSET(field)                                              \
	XNVME_STATIC_ASSERT(offsetof(struct xnvme_mem_info, field) ==       \
				    offsetof(struct upcie_mem_info, field), \
			    "Incorrect offset")
XNVME_STATIC_ASSERT(sizeof(struct xnvme_mem_info) == sizeof(struct upcie_mem_info),
		    "Incorrect size")
MEM_INFO_OFFSET(kind)
MEM_INFO_OFFSET(owner)
MEM_INFO_OFFSET(va)
MEM_INFO_OFFSET(nbytes)
MEM_INFO_OFFSET(dmabuf_offset)
MEM_INFO_OFFSET(dmabuf_fd)
XNVME_STATIC_ASSERT((int)XNVME_MEM_KIND_HOST == (int)UPCIE_MEM_KIND_HOST, "Incorrect value")
XNVME_STATIC_ASSERT((int)XNVME_MEM_KIND_DEVICE == (int)UPCIE_MEM_KIND_DEVICE, "Incorrect value")
XNVME_STATIC_ASSERT((int)XNVME_MEM_KIND_MMIO == (int)UPCIE_MEM_KIND_MMIO, "Incorrect value")

#define INFO_NVME_OFFSET(field)                                                        \
	XNVME_STATIC_ASSERT(offsetof(struct xnvme_queue_info, nvme.field) -            \
					    offsetof(struct xnvme_queue_info, nvme) == \
				    offsetof(struct nvme_qpair_info, field),           \
			    "Incorrect offset")
XNVME_STATIC_ASSERT(sizeof(((struct xnvme_queue_info *)0)->nvme) == sizeof(struct nvme_qpair_info),
		    "Incorrect size")
INFO_NVME_OFFSET(qid)
INFO_NVME_OFFSET(depth)
INFO_NVME_OFFSET(sqe_nbytes)
INFO_NVME_OFFSET(cqe_nbytes)
INFO_NVME_OFFSET(sqdb)
INFO_NVME_OFFSET(cqdb)
INFO_NVME_OFFSET(phase)

static struct nvme_controller_base *
_base(struct xnvme_dev *dev)
{
	return &xnvme_be_state(dev)->upcie_state.ctrlr->ctrl->base;
}

static struct nvme_controller *
_ctrl(struct xnvme_dev *dev)
{
	return xnvme_be_state(dev)->upcie_state.ctrlr->ctrl;
}

static void *
_bar0(struct xnvme_dev *dev)
{
	return _ctrl(dev)->dev.func.bars[0].region;
}

/* A pair at the caller's addresses and nothing from the heap, since xNVMe never touches it */
static int
_init_external(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts, uint64_t sq_iova,
	       uint64_t cq_iova)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_dev *dev = queue->base.dev;
	uint32_t depth = queue->base.capacity + 1, qid = 0;
	struct nvme_controller_base *base = _base(dev);
	struct nvme_qpair_info info;
	int err;

	if (depth - 1 > nvme_reg_cap_get_mqes(base->cap)) {
		XNVME_DEBUG("FAILED: depth(%u) above %u", depth,
			    (unsigned)nvme_reg_cap_get_mqes(base->cap) + 1);
		return -ERANGE;
	}
	if (g_upcie_rte.connection.alive) {
		struct nvme_ioqpair allocation = {0};

		err = xnvme_be_upcie_ipc_client_qpair_alloc_at(
			xnvme_be_state(dev)->upcie_state.ctrlr, (uint16_t)depth, opts->sq,
			opts->cq, &allocation);
		qid = allocation.qid;
	} else {
		err = xnvme_be_upcie_ctrlr_qpair_create_at(dev, sq_iova, cq_iova, (uint16_t)depth,
							   &qid);
	}
	if (err) {
		return err;
	}
	err = nvme_qpair_info_init(&info, base->cap, base->cc, qid, depth);
	if (err || info.cqdb + 4 > DOORBELLS_NBYTES) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the exported page", qid);
		xnvme_be_upcie_ctrlr_qpair_delete_id(dev, qid);
		return -EPROTO;
	}
	upcie_queue->qpair.qid = qid;
	upcie_queue->qpair.depth = (uint16_t)depth;
	upcie_queue->qpair.sq = opts->sq;
	upcie_queue->qpair.cq = opts->cq;
	upcie_queue->qpair.sqdb = (char *)_bar0(dev) + nvme_reg_sqtdbl(base->cap, qid);
	upcie_queue->qpair.cqdb = (char *)_bar0(dev) + nvme_reg_cqhdbl(base->cap, qid);
	upcie_queue->doorbells_fd = _export_doorbells(dev);

	return 0;
}

int
xnvme_be_upcie_queue_get_info(struct xnvme_queue *queue, struct xnvme_queue_info *info)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct nvme_controller_base *base = _base(queue->base.dev);
	void *bar0 = _bar0(queue->base.dev);
	struct nvme_qpair_info ninfo;
	int err;

	info->regs.cap = nvme_mmio_cap_read(bar0);
	info->regs.vs = mmio_read32(bar0, NVME_REG_VS);
	info->regs.csts = nvme_mmio_csts_read(bar0);

	err = nvme_qpair_info_init(&ninfo, base->cap, base->cc, upcie_queue->qpair.qid,
				   upcie_queue->qpair.depth);
	if (err) {
		return err;
	}
	memcpy(&info->nvme, &ninfo, sizeof(info->nvme));
	if (!(queue->base.opts & XNVME_QUEUE_EXTERNAL)) {
		return 0;
	}

	xnvme_be_upcie_mem_describe(upcie_queue->qpair.sq, (size_t)ninfo.depth * ninfo.sqe_nbytes,
				    &info->sq);
	xnvme_be_upcie_mem_describe(upcie_queue->qpair.cq, (size_t)ninfo.depth * ninfo.cqe_nbytes,
				    &info->cq);
	info->doorbells.kind = XNVME_MEM_KIND_MMIO;
	info->doorbells.owner = _ctrl(queue->base.dev)->dev.func.addr.value;
	info->doorbells.va =
		(uint64_t)(uintptr_t)_bar0(queue->base.dev) + XNVME_BE_UPCIE_DOORBELL_OFFSET;
	info->doorbells.nbytes = DOORBELLS_NBYTES;
	info->doorbells.dmabuf_fd = upcie_queue->doorbells_fd;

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

	err = _dev_check(queue->base.dev);
	if (err) {
		return err;
	}
	if (((uintptr_t)opts->sq & 0xFFF) || ((uintptr_t)opts->cq & 0xFFF) ||
	    ((uintptr_t)opts->cq_mirror & 0xFFF)) {
		XNVME_DEBUG("FAILED: a queue off a 4096-byte boundary");
		return -EINVAL;
	}
	if (g_upcie_rte.connection.alive) {
		/* The server translates the placement; xNVMe drives the queues it gets back */
		if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
			return _init_external(queue, opts, 0, 0);
		}
		err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, &upcie_queue->qpair,
							   depth, opts->sq, opts->cq);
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
