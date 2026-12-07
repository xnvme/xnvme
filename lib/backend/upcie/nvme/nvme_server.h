// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The NVMe domain of nvme_ipc_msg.h on the server base of upcie_server.h
 *
 * The application opens each controller on the server's heap, with the
 * admin queue in that heap, and hands it over with nvme_server_ctrlr_add(), which
 * adds its device to the server; the controller's device index is the order
 * of the calls. nvme_server_init() sets the server's domain, and the base
 * answers region information from the controller's device. The domain serves
 * the commands of nvme_ipc_msg.h, deletes a client's queue pairs at its
 * release, stops a controller whose delete failed, and after a reset sends
 * NVME_IPC_OP_CTRLR_RESET to each client of the controller.
 *
 * Every callback runs under the base's lock, and admin commands are
 * submitted and completed there, so a long admin command holds every client
 * of every controller for its duration. The domain starts no thread. A domain
 * that submits admin commands on threads of its own answers with -EINPROGRESS,
 * and checks a queue pair's command with nvme_server_qpair_hold() before it
 * passes the command to its thread.
 *
 * @file nvme_server.h
 * @version 0.13.0
 */

#ifndef __UPCIE_NVME_SERVER_H
#define __UPCIE_NVME_SERVER_H

/** The command identifier of the admin commands a client sends */
#define NVME_SERVER_ADMIN_CID 7

/**
 * An I/O queue pair a client holds, by its qid
 */
struct nvme_server_qpair {
	struct upcie_server_conn *conn; ///< The client, NULL for a free entry
	struct nvme_qpair qp;
	size_t sq_offset;
	size_t cq_offset;
	size_t prp_offset;
	struct upcie_server_map *sq_held; ///< The region under a placed SQ, or NULL
	struct upcie_server_map *cq_held; ///< The region under a placed CQ, or NULL
	int lost;  ///< Gone with a reset; its qid is reserved until the client frees it
	int stuck; ///< Its delete failed, so the controller may still reach its memory
};

struct nvme_server_ctrlr {
	struct nvme_controller *ctrlr;
	struct nvme_server_qpair *qpairs; ///< By qid, nqpairs of them
	uint32_t nqpairs;
	uint32_t generation; ///< Resets since nvme_server_ctrlr_add()
};

struct nvme_server {
	struct upcie_server *srv;
	struct dmamem_heap *heap;
	struct nvme_server_ctrlr ctrlrs[UPCIE_SERVER_DEVS_MAX];
	uint32_t nctrlrs;

	/**
	 * Reset the controller and set it up again on the same heap, with a new
	 * admin queue and nvme_controller_set_nqueues(); return 0 or a negative
	 * errno. The domain then frees the old queues and keeps the qids of
	 * those the clients still hold. NULL answers UPCIE_IPC_OP_DEVICE_RESET
	 * with -ENOSYS
	 */
	int (*ctrlr_reset)(void *arg, uint32_t dev_index, struct nvme_controller *ctrlr);
	void *ctrlr_reset_arg;
};

/**
 * The qpair entries a controller needs, one past the most qids it allocated
 */
static inline uint32_t
nvme_server_nqpairs(const struct nvme_controller *ctrlr)
{
	uint32_t n = (ctrlr->base.nsqa < ctrlr->base.ncqa) ? ctrlr->base.nsqa : ctrlr->base.ncqa;

	return n + 1;
}

static inline int
nvme_server_qpairs_grow(struct nvme_server_ctrlr *c)
{
	uint32_t n = nvme_server_nqpairs(c->ctrlr);
	struct nvme_server_qpair *qpairs;

	if (n <= c->nqpairs) {
		return 0;
	}
	qpairs = realloc(c->qpairs, n * sizeof(*qpairs));
	if (!qpairs) {
		return -ENOMEM;
	}
	memset(&qpairs[c->nqpairs], 0, (n - c->nqpairs) * sizeof(*qpairs));
	c->qpairs  = qpairs;
	c->nqpairs = n;

	return 0;
}

/**
 * Let go of what a queue pair holds once the controller no longer reaches it
 */
static inline void
nvme_server_qpair_drop(struct nvme_server *ns, struct nvme_server_qpair *e)
{
	if (e->sq_held) {
		upcie_server_region_put(e->sq_held);
	}
	if (e->cq_held) {
		upcie_server_region_put(e->cq_held);
	}
	nvme_qpair_term(&e->qp, ns->heap, e->sq_offset, e->cq_offset, e->prp_offset);
	memset(e, 0, sizeof(*e));
}

/**
 * Delete a queue pair on the controller, and drop it when the controller let go
 *
 * @return 0, or the delete's errno, after which the entry is stuck
 */
static inline int
nvme_server_qpair_delete(struct nvme_server *ns, struct nvme_server_ctrlr *c,
			 struct nvme_server_qpair *e)
{
	int err;

	// On success the delete frees the queues' memory and the qid, and zeroes qp
	err = nvme_controller_delete_io_qpair(c->ctrlr, &e->qp, ns->heap, e->sq_offset,
					      e->cq_offset, e->prp_offset);
	if (err) {
		e->stuck = 1;
		return err;
	}
	nvme_server_qpair_drop(ns, e);

	return 0;
}

static inline int
nvme_server_op_ctrlr(struct nvme_server_ctrlr *c, struct upcie_ipc_hdr *msg, size_t buf_nbytes)
{
	struct nvme_ipc_ctrlr *r = (void *)msg;

	if (buf_nbytes < sizeof(*r)) {
		return -EINVAL;
	}
	r->base = c->ctrlr->base;

	return sizeof(*r);
}

static inline int
nvme_server_op_admin_cmd(struct nvme_server *ns, uint32_t dev_index, struct nvme_server_ctrlr *c,
			 struct upcie_ipc_hdr *msg)
{
	struct nvme_ipc_admin_cmd *a = (void *)msg;
	struct nvme_completion cpl   = {0};
	struct nvme_command cmd;
	int err;

	if (msg->nbytes < sizeof(*a)) {
		return -EINVAL;
	}
	switch (a->cmd.opc) {
	case 0x00: // Delete I/O Submission Queue
	case 0x01: // Create I/O Submission Queue
	case 0x04: // Delete I/O Completion Queue
	case 0x05: // Create I/O Completion Queue
	case 0x7C: // Doorbell Buffer Config
		return -EPERM;
	}
	cmd = a->cmd;
	err = nvme_admin_sync(c->ctrlr, &cmd, NVME_SERVER_ADMIN_CID, &cpl);
	// An error status is the command's answer, not a failure to submit it
	if ((err == -EIO) && ((cpl.status >> 1) & 0x7FF)) {
		err = 0;
	}
	if (err == -EAGAIN) {
		// A late completion would answer the next command, so the admin
		// queue serves nothing more until a reset
		ns->srv->devs[dev_index].status.flags |= UPCIE_IPC_DEV_FLAG_FAILED;
		return -ETIMEDOUT;
	}
	if (err) {
		return err;
	}
	a->cpl = cpl;

	return sizeof(*a);
}

static inline void
nvme_server_qpair_reply(struct nvme_ioqpair *out, const struct nvme_server_qpair *e)
{
	out->sq_offset  = e->sq_offset;
	out->cq_offset  = e->cq_offset;
	out->prp_offset = e->prp_offset;
	out->qid        = e->qp.qid;
	out->depth      = e->qp.depth;
	out->_rsvd      = 0;
}

/**
 * Resolve a run of a described region to one address the controller reaches
 *
 * hostmem_shared_desc_addr() refuses a run that leaves its granule. A queue may span granules of
 * a LUT description where they are adjacent in physical memory, as in a hugepage-backed
 * udmabuf mapped without an IOMMU; scattered granules are refused with -ERANGE.
 */
static inline int
nvme_server_desc_run(const struct hostmem_shared_desc *desc, uint64_t offset, uint64_t nbytes,
		     uint64_t *addr)
{
	uint64_t gran, at, next;
	int err;

	if (!desc || (HOSTMEM_SHARED_LUT != desc->kind)) {
		return hostmem_shared_desc_addr(desc, offset, nbytes, addr);
	}
	if (!addr || !nbytes || (desc->gran_shift >= 64)) {
		return -EINVAL;
	}
	if ((offset > desc->nbytes) || (nbytes > (desc->nbytes - offset))) {
		return -ERANGE;
	}

	err = hostmem_shared_desc_addr(desc, offset, 1, addr);
	if (err) {
		return err;
	}
	gran = (uint64_t)1 << desc->gran_shift;
	for (at = (offset | (gran - 1)) + 1; at < offset + nbytes; at += gran) {
		err = hostmem_shared_desc_addr(desc, at, 1, &next);
		if (err) {
			return err;
		}
		if (next != *addr + (at - offset)) {
			return -ERANGE;
		}
	}

	return 0;
}

/**
 * Hold the region a placed queue lies in, at an address the controller reaches
 */
static inline int
nvme_server_queue_hold(struct nvme_server *ns, struct upcie_server_conn *conn, uint32_t dev_index,
		       uint64_t region, uint64_t offset, uint64_t nbytes, uint32_t access,
		       uint64_t *iova, struct upcie_server_map **held)
{
	const struct upcie_ipc_ring_buf buf = {
		.region = region, .offset = offset, .nbytes = nbytes};
	struct upcie_server_map *map;
	int err;

	err = upcie_server_region_get(conn, &buf, access, iova, &map);
	if (err) {
		return err;
	}
	if (ns->srv->aspace_flags[map->status.aspace] & UPCIE_SERVER_ASPACE_UNTRANSLATED) {
		upcie_server_region_put(map);
		return -EOPNOTSUPP;
	}
	// A described mapping holds the queue only where the queue is physically contiguous
	if ((map->desc_offset != UPCIE_IPC_DMA_MAP_NO_DESC) &&
	    nvme_server_desc_run(
		    (const void *)((char *)ns->srv->heap->dmem->base_va + map->desc_offset),
		    offset, nbytes, iova)) {
		upcie_server_region_put(map);
		return -EOPNOTSUPP;
	}
	if ((map->status.kind != UPCIE_IPC_MAP_KIND_HEAP) &&
	    (map->status.aspace != conn->aspaces[dev_index])) {
		upcie_server_region_put(map);
		return -EINVAL;
	}
	// A queue starts on a memory page of the controller's, 4 KiB as CC.MPS=0
	if (*iova & (4096 - 1)) {
		upcie_server_region_put(map);
		return -EINVAL;
	}
	*held = map;

	return 0;
}

/**
 * The queues of a QPAIR_ALLOC, between nvme_server_qpair_hold() and the queue
 * pair's creation
 */
struct nvme_server_qpair_hold {
	uint16_t depth;
	uint64_t sq_iova;                 ///< 0 for an SQ in the heap
	uint64_t cq_iova;                 ///< 0 for a CQ in the heap
	struct upcie_server_map *sq_held; ///< The region under a placed SQ, or NULL
	struct upcie_server_map *cq_held; ///< The region under a placed CQ, or NULL
};

/**
 * Let go of the regions of a hold whose queue pair was not created
 *
 * Needs no lock, so the thread that failed to create the queue pair calls it.
 */
static inline void
nvme_server_qpair_unhold(struct nvme_server_qpair_hold *hold)
{
	if (hold->sq_held) {
		upcie_server_region_put(hold->sq_held);
	}
	if (hold->cq_held) {
		upcie_server_region_put(hold->cq_held);
	}
	hold->sq_held = NULL;
	hold->cq_held = NULL;
}

/**
 * Check a QPAIR_ALLOC, and hold the regions its placed queues lie in
 *
 * Called under the base's lock, as from handle(). A domain that creates queue
 * pairs on a thread of its own passes the hold to that thread, which creates
 * the queue pair at sq_iova and cq_iova and keeps the held regions with it, or
 * calls nvme_server_qpair_unhold().
 *
 * @return 0 with the regions held; -EINVAL for a short command, flags not
 *         zero, a depth below 2, a queue in the heap at an offset, or a placed
 *         queue in another address space or off a 4 KiB page; -EOPNOTSUPP for
 *         a placed queue the controller does not reach at one address; an
 *         errno of upcie_server_region_get(); on error nothing is held
 */
static inline int
nvme_server_qpair_hold(struct nvme_server *ns, struct upcie_server_conn *conn, uint32_t dev_index,
		       const struct upcie_ipc_hdr *msg, struct nvme_server_qpair_hold *hold)
{
	const struct nvme_ipc_qpair_alloc *q = (const void *)msg;
	int err;

	memset(hold, 0, sizeof(*hold));
	if ((msg->nbytes < sizeof(*q)) || q->flags || (q->depth < 2) ||
	    ((q->sq.region == NVME_IPC_QUEUE_IN_HEAP) && q->sq.offset) ||
	    ((q->cq.region == NVME_IPC_QUEUE_IN_HEAP) && q->cq.offset)) {
		return -EINVAL;
	}
	hold->depth = q->depth;
	if (q->cq.region != NVME_IPC_QUEUE_IN_HEAP) {
		err = nvme_server_queue_hold(
			ns, conn, dev_index, q->cq.region, q->cq.offset,
			(uint64_t)hold->depth * sizeof(struct nvme_completion),
			UPCIE_IPC_DMA_MAP_FLAG_WRITE, &hold->cq_iova, &hold->cq_held);
		if (err) {
			return err;
		}
	}
	if (q->sq.region != NVME_IPC_QUEUE_IN_HEAP) {
		err = nvme_server_queue_hold(ns, conn, dev_index, q->sq.region, q->sq.offset,
					     (uint64_t)hold->depth * sizeof(struct nvme_command),
					     UPCIE_IPC_DMA_MAP_FLAG_READ, &hold->sq_iova,
					     &hold->sq_held);
		if (err) {
			nvme_server_qpair_unhold(hold);
			return err;
		}
	}

	return 0;
}

/**
 * Create the queue pair of a hold on the controller, and fill msg's reply
 *
 * Called under the base's lock: the queues come from ns->heap, and c->qpairs
 * grows. The queue pair keeps the held regions, and the hold is emptied; on
 * error the caller still holds them.
 *
 * @return The reply's nbytes, or a negative errno
 */
static inline int
nvme_server_qpair_create(struct nvme_server *ns, struct upcie_server_conn *conn,
			 struct nvme_server_ctrlr *c, struct nvme_server_qpair_hold *hold,
			 struct upcie_ipc_hdr *msg)
{
	struct nvme_ipc_qpair_alloc *q = (void *)msg;
	struct nvme_server_qpair *e;
	struct nvme_qpair qp;
	size_t sq_offset = 0, cq_offset = 0, prp_offset = 0;
	int err;

	err = nvme_server_qpairs_grow(c);
	if (err) {
		return err;
	}
	err = nvme_controller_create_io_qpair_at(c->ctrlr, &qp, hold->depth, ns->heap, &sq_offset,
						 &cq_offset, &prp_offset, hold->sq_iova,
						 hold->cq_iova);
	if (err) {
		return err;
	}

	e             = &c->qpairs[qp.qid];
	e->conn       = conn;
	e->qp         = qp;
	e->sq_offset  = sq_offset;
	e->cq_offset  = cq_offset;
	e->prp_offset = prp_offset;
	e->sq_held    = hold->sq_held;
	e->cq_held    = hold->cq_held;
	hold->sq_held = NULL;
	hold->cq_held = NULL;
	nvme_server_qpair_reply(&q->qpair, e);

	return sizeof(*q);
}

static inline int
nvme_server_op_qpair_alloc(struct nvme_server *ns, struct upcie_server_conn *conn,
			   uint32_t dev_index, struct nvme_server_ctrlr *c,
			   struct upcie_ipc_hdr *msg)
{
	struct nvme_server_qpair_hold hold;
	int n;

	n = nvme_server_qpair_hold(ns, conn, dev_index, msg, &hold);
	if (n) {
		return n;
	}
	n = nvme_server_qpair_create(ns, conn, c, &hold, msg);
	if (n < 0) {
		nvme_server_qpair_unhold(&hold);
	}

	return n;
}

static inline int
nvme_server_op_qpair_free(struct nvme_server *ns, struct upcie_server_conn *conn,
			  struct nvme_server_ctrlr *c, struct upcie_ipc_hdr *msg)
{
	struct nvme_ipc_qpair_free *f = (void *)msg;
	struct nvme_server_qpair *e;
	int err;

	if (msg->nbytes < sizeof(*f)) {
		return -EINVAL;
	}
	if (!f->qid || (f->qid >= c->nqpairs) || (c->qpairs[f->qid].conn != conn)) {
		return -ENOENT;
	}
	e = &c->qpairs[f->qid];
	if (e->stuck) {
		return -EIO;
	}
	if (e->lost) {
		nvme_qid_free(c->ctrlr->qids, (uint16_t)f->qid);
		memset(e, 0, sizeof(*e));
		return sizeof(f->hdr);
	}

	err = nvme_server_qpair_delete(ns, c, e);

	return err ? err : (int)sizeof(f->hdr);
}

/**
 * The domain's handle: the commands of nvme_ipc_msg.h
 */
static inline int
nvme_server_handle(void *arg, struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
		   size_t buf_nbytes, int *UPCIE_UNUSED(fds), uint32_t UPCIE_UNUSED(nfds),
		   int *UPCIE_UNUSED(reply_fds), uint32_t *UPCIE_UNUSED(reply_nfds))
{
	struct nvme_server *ns   = arg;
	struct nvme_ipc_hdr *hdr = (void *)msg;
	struct nvme_server_ctrlr *c;
	int err;

	if ((msg->nbytes < sizeof(*hdr)) || (msg->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
		return -EINVAL;
	}
	err = upcie_server_dev_check(ns->srv, conn, msg->dev_index);
	if (err) {
		return err;
	}
	if (msg->dev_index >= ns->nctrlrs) {
		return -ENODEV;
	}
	c = &ns->ctrlrs[msg->dev_index];

	if ((hdr->op != NVME_IPC_OP_CTRLR) && conn->mediated) {
		return -EPERM;
	}
	switch (hdr->op) {
	case NVME_IPC_OP_CTRLR:
		return nvme_server_op_ctrlr(c, msg, buf_nbytes);
	case NVME_IPC_OP_ADMIN_CMD:
		return nvme_server_op_admin_cmd(ns, msg->dev_index, c, msg);
	case NVME_IPC_OP_QPAIR_ALLOC:
		return nvme_server_op_qpair_alloc(ns, conn, msg->dev_index, c, msg);
	case NVME_IPC_OP_QPAIR_FREE:
		return nvme_server_op_qpair_free(ns, conn, c, msg);
	default:
		return -ENOSYS;
	}
}

/**
 * Delete every queue pair of the client
 *
 * @return 0, or -EIO when a delete failed, which has the base stop the
 *         client's controllers before it frees the client's memory
 */
static inline int
nvme_server_release(void *arg, struct upcie_server_conn *conn)
{
	struct nvme_server *ns = arg;
	int failed             = 0;

	for (uint32_t i = 0; i < ns->nctrlrs; ++i) {
		struct nvme_server_ctrlr *c = &ns->ctrlrs[i];

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			struct nvme_server_qpair *e = &c->qpairs[qid];

			if ((e->conn != conn) || e->stuck) {
				continue;
			}
			if (e->lost) {
				nvme_qid_free(c->ctrlr->qids, (uint16_t)qid);
				memset(e, 0, sizeof(*e));
				continue;
			}
			if (nvme_server_qpair_delete(ns, c, e)) {
				failed = 1;
			}
		}
	}

	return failed ? -EIO : 0;
}

/**
 * Stop a controller that may still reach the client's memory: it cannot be
 * stopped for one client alone, so the base clears Bus Master Enable
 */
static inline int
nvme_server_stop(void *arg, struct upcie_server_conn *conn, uint32_t dev_index)
{
	struct nvme_server *ns = arg;
	struct nvme_server_ctrlr *c;

	if (dev_index >= ns->nctrlrs) {
		return 0;
	}
	c = &ns->ctrlrs[dev_index];
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		if ((c->qpairs[qid].conn == conn) && c->qpairs[qid].stuck) {
			return -EIO;
		}
	}

	return 0;
}

/**
 * Forget the client in the queue pairs whose delete failed; they stay, with
 * their qids and memory, until the controller is reset
 */
static inline void
nvme_server_released(void *arg, struct upcie_server_conn *conn)
{
	struct nvme_server *ns = arg;

	for (uint32_t i = 0; i < ns->nctrlrs; ++i) {
		struct nvme_server_ctrlr *c = &ns->ctrlrs[i];

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			if (c->qpairs[qid].conn == conn) {
				c->qpairs[qid].conn = NULL;
			}
		}
	}
}

/**
 * Reset a controller with the application's ctrlr_reset, drop every queue pair
 * on it, keep the qids of the clients' until they free them, and tell each
 * client of the controller
 */
static inline int
nvme_server_reset(void *arg, uint32_t dev_index)
{
	struct nvme_server *ns = arg;
	struct nvme_server_ctrlr *c;
	int err;

	if (!ns->ctrlr_reset) {
		return -ENOSYS;
	}
	if (dev_index >= ns->nctrlrs) {
		return -ENODEV;
	}
	c   = &ns->ctrlrs[dev_index];
	err = ns->ctrlr_reset(ns->ctrlr_reset_arg, dev_index, c->ctrlr);
	if (err) {
		return err;
	}
	c->generation += 1;
	nvme_qid_bitmap_init(c->ctrlr->qids);

	// The reset took every I/O queue, so the controller reaches none of their memory
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		struct nvme_server_qpair *e    = &c->qpairs[qid];
		struct upcie_server_conn *conn = e->conn;

		if (!conn && !e->stuck) {
			continue;
		}
		if (!e->lost) {
			nvme_server_qpair_drop(ns, e);
		}
		if (conn) {
			e->conn = conn;
			e->lost = 1;
			nvme_qid_alloc(c->ctrlr->qids, (uint16_t)qid);
		}
	}
	err = nvme_server_qpairs_grow(c);
	if (err) {
		return err;
	}

	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		struct upcie_server_conn *conn     = &ns->srv->conns[i];
		struct nvme_ipc_ctrlr_reset notice = {0};

		if ((conn->sock < 0) || conn->closing || !(conn->devs & (1ULL << dev_index))) {
			continue;
		}
		notice.hdr.hdr.op        = UPCIE_IPC_OP_DOMAIN;
		notice.hdr.hdr.nbytes    = sizeof(notice);
		notice.hdr.hdr.dev_index = dev_index;
		notice.hdr.op            = NVME_IPC_OP_CTRLR_RESET;
		notice.generation        = c->generation;
		upcie_server_notice(ns->srv, conn, &notice.hdr.hdr, 0);
	}

	return 0;
}

/**
 * The domain's blob of the status: struct nvme_ipc_status and an entry per
 * controller
 */
static inline int
nvme_server_status(void *arg, void *buf, size_t nbytes)
{
	struct nvme_server *ns                = arg;
	struct nvme_ipc_status *st            = buf;
	struct nvme_ipc_status_ctrlr *entries = (void *)(st + 1);
	size_t need                           = sizeof(*st) + ns->nctrlrs * sizeof(*entries);

	if (nbytes < need) {
		return -EMSGSIZE;
	}
	st->nctrlrs      = ns->nctrlrs;
	st->ctrlr_nbytes = sizeof(*entries);
	for (uint32_t i = 0; i < ns->nctrlrs; ++i) {
		const struct nvme_server_ctrlr *c = &ns->ctrlrs[i];
		uint32_t n                        = 0;

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			n += c->qpairs[qid].conn ? 1 : 0;
		}
		entries[i].nsqa    = c->ctrlr->base.nsqa;
		entries[i].ncqa    = c->ctrlr->base.ncqa;
		entries[i].nqpairs = n;
	}

	return (int)need;
}

/**
 * Export a range of a controller's doorbells as a dma-buf
 *
 * The range lies from SQ0TDBL to the end of the 4 KiB page that holds the
 * last doorbell of the I/O queues the controller allocated, so that a range
 * of whole pages holds every doorbell. It holds the doorbells of the admin
 * queue and of every client's queues. The base returns EPERM to a mediated
 * client before this is called, and a client in
 * UPCIE_IPC_ARRANGEMENT_DELEGATED reaches all of BAR0 through
 * UPCIE_IPC_OP_DEVICE_GET_REGION_INFO.
 *
 * @return 0 with *fd set; -EACCES for a range outside the doorbells; otherwise
 *         as upcie_device_region_export()
 */
static inline int
nvme_server_region_export(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn),
			  uint32_t dev_index, uint32_t index, uint64_t offset, uint64_t nbytes,
			  int *fd)
{
	struct nvme_server *ns = arg;
	struct nvme_controller *ctrlr;
	uint32_t qid_max;
	uint64_t end;
	int err;

	if (dev_index >= ns->nctrlrs) {
		return -ENODEV;
	}
	ctrlr   = ns->ctrlrs[dev_index].ctrlr;
	qid_max = (ctrlr->base.nsqa > ctrlr->base.ncqa) ? ctrlr->base.nsqa : ctrlr->base.ncqa;
	end     = (nvme_reg_cqhdbl(ctrlr->base.cap, qid_max) + 4 + 4095) & ~(uint64_t)4095;
	if ((index != VFIO_PCI_BAR0_REGION_INDEX) || (offset < NVME_REG_SQ0TDBL) ||
	    (offset > end) || (nbytes > end - offset)) {
		return -EACCES;
	}
	err = upcie_device_region_export(&ctrlr->dev, index, offset, nbytes);
	if (err < 0) {
		return err;
	}
	*fd = err;

	return 0;
}

/**
 * Make the NVMe domain the server's
 *
 * @param ns The domain
 * @param srv The server, after upcie_server_init()
 * @param heap The heap the controllers' queues are carved from, the server's
 */
static inline void
nvme_server_init(struct nvme_server *ns, struct upcie_server *srv, struct dmamem_heap *heap)
{
	memset(ns, 0, sizeof(*ns));
	ns->srv     = srv;
	ns->heap    = heap;
	srv->domain = (struct upcie_server_domain){
		.name          = NVME_IPC_DOMAIN_NAME " 1",
		.arg           = ns,
		.handle        = nvme_server_handle,
		.release       = nvme_server_release,
		.released      = nvme_server_released,
		.stop          = nvme_server_stop,
		.reset         = nvme_server_reset,
		.region_export = nvme_server_region_export,
		.status        = nvme_server_status,
		.status_nbytes = sizeof(struct nvme_ipc_status),
	};
}

/**
 * Serve a controller, opened on the server's heap and sent
 * nvme_controller_set_nqueues(), as the next device index, its device added
 * with upcie_server_dev_add()
 *
 * @return The controller's device index; -EINVAL when the server has devices
 *         that are not the domain's controllers; -ENOSPC when it serves as
 *         many as it can; otherwise as upcie_server_dev_add(), or -ENOMEM
 */
static inline int
nvme_server_ctrlr_add(struct nvme_server *ns, struct nvme_controller *ctrlr)
{
	struct nvme_server_ctrlr *c;
	int err;

	if (ns->nctrlrs >= UPCIE_SERVER_DEVS_MAX) {
		return -ENOSPC;
	}
	if (ns->srv->ndevs != ns->nctrlrs) {
		return -EINVAL;
	}
	c = &ns->ctrlrs[ns->nctrlrs];
	memset(c, 0, sizeof(*c));
	c->ctrlr = ctrlr;
	err      = nvme_server_qpairs_grow(c);
	if (err) {
		return err;
	}
	err = upcie_server_dev_add(ns->srv, &ctrlr->dev);
	if (err < 0) {
		free(c->qpairs);
		c->qpairs = NULL;
		return err;
	}
	ns->nctrlrs += 1;
	ns->srv->domain.status_nbytes = sizeof(struct nvme_ipc_status) +
					ns->nctrlrs * sizeof(struct nvme_ipc_status_ctrlr);

	return (int)(ns->nctrlrs - 1);
}

/**
 * Free the domain's tables, after upcie_server_term() released every client
 */
static inline void
nvme_server_term(struct nvme_server *ns)
{
	for (uint32_t i = 0; i < ns->nctrlrs; ++i) {
		free(ns->ctrlrs[i].qpairs);
		ns->ctrlrs[i].qpairs = NULL;
	}
	ns->nctrlrs = 0;
}

#endif /* __UPCIE_NVME_SERVER_H */
