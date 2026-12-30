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
 * The page of doorbells as a dma-buf, which the server exports where vfio-pci exports it, from
 * Linux 6.19; -1 where nothing is exported
 */
static int
_export_doorbells(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int fd, err;

	err = xnvme_be_upcie_ipc_client_doorbells_export(
		state->ctrlr, XNVME_BE_UPCIE_DOORBELL_OFFSET, DOORBELLS_NBYTES, &fd);
	if (err) {
		XNVME_DEBUG("INFO: xnvme_be_upcie_ipc_client_doorbells_export(); err(%d)", err);
		return -1;
	}

	return fd;
}

/*
 * A pair at the caller's addresses that another device drives; the heap gives it nothing. A
 * client of a server has the server create it, with both queues in one dma-buf registration.
 */
static int
_init_external(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_dev *dev = queue->base.dev;
	struct xnvme_be_upcie_ctrlr *ctrlr = xnvme_be_state(dev)->upcie_state.ctrlr;
	uint32_t depth = queue->base.capacity + 1, qid = 0, stride;
	uint64_t cap = nvme_mmio_cap_read(_bar0(dev));
	struct nvme_ioqpair allocation = {0};
	int err;

	if (depth - 1 > nvme_reg_cap_get_mqes(cap)) {
		XNVME_DEBUG("FAILED: depth(%u) above %u", depth,
			    (unsigned)nvme_reg_cap_get_mqes(cap) + 1);
		return -ERANGE;
	}

	err = xnvme_be_upcie_ipc_client_qpair_alloc_at(ctrlr, (uint16_t)depth, opts->sq, opts->cq,
						       &allocation, &upcie_queue->lost_seen);
	qid = allocation.qid;
	if (err) {
		XNVME_DEBUG("FAILED: creating an external queue of %u; err(%d)", depth, err);
		return err;
	}

	stride = _db_stride(cap);
	if ((2 * qid + 1) * stride + 4 > DOORBELLS_NBYTES) {
		XNVME_DEBUG("FAILED: the doorbells of qid(%u) lie past the first page", qid);
		xnvme_be_upcie_cplane_free_qpair_at(ctrlr, qid);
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
	err = xnvme_be_upcie_cplane_free_qpair_at(xnvme_be_state(dev)->upcie_state.ctrlr,
						  upcie_queue->qpair.qid);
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

int
xnvme_be_upcie_queue_init_placed(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	uint16_t depth = queue->base.capacity + 1;
	int err;

	if (((uintptr_t)opts->sq & 0xFFF) || ((uintptr_t)opts->cq & 0xFFF) ||
	    ((uintptr_t)opts->cq_mirror & 0xFFF)) {
		XNVME_DEBUG("FAILED: a queue off a 4096-byte boundary");
		return -EINVAL;
	}

	upcie_queue->doorbells_fd = -1;
	/* Only a client of a server creates queues; the server translates the placement, and xNVMe
	 * drives the queues it gets back */
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}
	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return _init_external(queue, opts);
	}
	err = xnvme_be_upcie_cplane_alloc_qpair_at(state->ctrlr, &upcie_queue->qpair, depth,
						   opts->sq, opts->cq, &upcie_queue->lost_seen);
	if (err) {
		XNVME_DEBUG("FAILED: creating a placed queue of %u; err(%d)", depth, err);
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

#endif
