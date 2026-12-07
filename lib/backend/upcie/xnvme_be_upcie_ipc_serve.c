// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The listener of the uPCIe device server protocol, beside nvme_cplane: uPCIe's server base
 * answers version, admission, device information, region information, the heap, mappings and
 * status for the controllers HOMI holds, and the NVMe domain below answers the commands of
 * uPCIe's nvme_ipc_msg.h. It runs on the thread that reads nvme_cplane.
 *
 * A command that submits an admin command is answered from the controller's thread, which owns
 * the admin queue, never under the base's lock. Locks are taken in the order: the base's lock,
 * g_upcie_ipc_lock, g_upcie_rte.mem.lock; xnvme_lock(), which serialises the admin queue, is
 * taken without either of the first two.
 */
#include <errno.h>

#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve.h>
#include <xnvme_be_upcie_cplane_serve_mem.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

static struct upcie_server g_upcie_ipc_srv;
static struct upcie_server_aspace_ops g_upcie_ipc_base_ops;
static char g_upcie_ipc_uris[XNVME_CPLANE_MAX_CTRLRS][XNVME_IDENT_URI_LEN];
static int g_upcie_ipc_alive;

/*
 * A mapping's cookie: HOMI's registration of a dma-buf, or the cookie of a mapping the base's
 * own mapper made, which the type1 mapper needs back
 */
struct ipc_map {
	struct xnvme_be_upcie_cplane_registration regs[XNVME_CPLANE_MAX_CTRLRS];
	uint64_t registered; ///< A bit per controller in 'regs' registered through
	uint64_t reaches;    ///< A bit per controller that reaches it, counted in 'ndmabufs'
	uint64_t base_cookie;
};

/*
 * An I/O queue pair a upcie_ipc client holds, by its qid
 */
struct ipc_qpair {
	struct upcie_server_conn *conn; ///< NULL for a free entry
	struct nvme_qpair qp;
	size_t sq_offset;
	size_t cq_offset;
	size_t prp_offset;
	struct upcie_server_map *sq_held; ///< The region under a placed SQ, or NULL
	struct upcie_server_map *cq_held; ///< The region under a placed CQ, or NULL
	int stuck; ///< Its delete failed, so the controller may still reach its memory
};

struct ipc_ctrlr {
	struct xnvme_dev *dev;
	struct nvme_controller *ctrl;
	struct ipc_qpair *qpairs; ///< By qid, nqpairs of them
	uint32_t nqpairs;
	uint32_t ndmabufs; ///< Dma-bufs of DMA_MAP it reaches
};

/*
 * A command a controller's thread answers; a connection has one owed at a time
 */
struct ipc_cmd {
	struct upcie_server_conn *conn;
	union {
		struct upcie_ipc_hdr hdr;
		struct nvme_ipc_hdr nvme;
		struct nvme_ipc_admin_cmd admin;
		struct nvme_ipc_qpair_alloc alloc;
		struct nvme_ipc_qpair_free free;
	} msg;
	struct nvme_server_qpair_hold hold;
};

/*
 * A client's release on one controller
 */
struct ipc_release {
	struct upcie_server_conn *conn;
	uint32_t dev_index;
};

struct ipc_conn {
	struct ipc_cmd cmd;
	struct ipc_release rel[XNVME_CPLANE_MAX_CTRLRS];
	int rel_pending; ///< Controllers whose part of the release has not finished
	int rel_failed;  ///< Whether a delete of the release failed
};

/* nvme_server_qpair_hold() takes the NVMe domain of uPCIe, of which it reads only srv */
static struct nvme_server g_upcie_ipc_ns;
static struct ipc_ctrlr g_upcie_ipc_ctrlrs[XNVME_CPLANE_MAX_CTRLRS];
static uint32_t g_upcie_ipc_nctrlrs;
static struct ipc_conn g_upcie_ipc_conns[UPCIE_SERVER_CONNS_MAX];

/* Guards g_upcie_ipc_ctrlrs[].qpairs and the release counts */
static pthread_mutex_t g_upcie_ipc_lock = PTHREAD_MUTEX_INITIALIZER;

static struct ipc_conn *
_ipc_conn(const struct upcie_server_conn *conn)
{
	return &g_upcie_ipc_conns[conn - g_upcie_ipc_srv.conns];
}

void
xnvme_be_upcie_ipc_serve_path(uint32_t homi_id, char *path, size_t nbytes)
{
	snprintf(path, nbytes, "/tmp/xnvme-homi-%u-upcie.sock", homi_id);
}

/*
 * The heap is HOMI's, which nvme_cplane and the controllers' threads allocate from under
 * g_upcie_rte.mem.lock; taken here inside the base's lock, so the base's lock comes first
 */
static int
_heap_alloc(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn), uint64_t nbytes,
	    uint64_t align, uint64_t *offset, uint64_t *alloc_nbytes)
{
	return xnvme_be_upcie_cplane_serve_buf_alloc(nbytes, align, offset, alloc_nbytes);
}

static void
_heap_free(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn), uint64_t offset)
{
	xnvme_be_upcie_cplane_serve_buf_free(offset);
}

/* dmamem_heap_free() frees the list nodes of the blocks it merges, so counting needs the lock */
static uint64_t
_heap_used(void *XNVME_UNUSED(arg))
{
	uint64_t used;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	used = dmamem_heap_used(&g_upcie_rte.mem.heap);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return used;
}

static void
_dma_count(const struct ipc_map *map, int delta)
{
	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		if (map->reaches & (1ULL << i)) {
			g_upcie_ipc_ctrlrs[i].ndmabufs += (uint32_t)delta;
		}
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);
}

static void
_dma_unregister(struct ipc_map *map)
{
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		if (map->registered & (1ULL << i)) {
			xnvme_be_upcie_cplane_serve_unregister_mem(&map->regs[i]);
		}
	}
	map->registered = 0;
}

/*
 * The controllers may translate through IOMMU domains of their own, so a dma-buf is registered
 * through every controller, at the IOVA of the first, as the heap is; a client may then point
 * any controller it attaches at it. A registration lands in all domains or in none.
 */
static int
_dma_register(struct ipc_map *map, int fd, const struct upcie_ipc_dma_map *cmd)
{
	uint32_t first = cmd->hdr.dev_index;
	int err;

	err = xnvme_be_upcie_cplane_serve_register_mem(fd, cmd->size, cmd->page_size,
						       g_upcie_ipc_uris[first], &map->regs[first]);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_serve_register_mem(); err(%d)", err);
		return err;
	}
	map->registered = 1ULL << first;

	/* Only a registration in a region is installed per device; the IOAS and the
	 * untranslated modes reach every controller through the one registration */
	if (map->regs[first].region < 0) {
		map->reaches =
			(g_upcie_ipc_nctrlrs < 64) ? (1ULL << g_upcie_ipc_nctrlrs) - 1 : ~0ULL;
		return 0;
	}

	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		if (i == first) {
			continue;
		}
		err = xnvme_be_upcie_cplane_serve_register_mem(fd, cmd->size, cmd->page_size,
							       g_upcie_ipc_uris[i], &map->regs[i]);
		if (err) {
			XNVME_DEBUG("FAILED: register_mem(%s); err(%d)", g_upcie_ipc_uris[i], err);
			_dma_unregister(map);
			return err;
		}
		map->registered |= 1ULL << i;
	}
	map->reaches = map->registered;

	return 0;
}

/*
 * A dma-buf at an IOVA the server chooses, or where no IOMMU translates, is registered as
 * nvme_cplane registers one: into the IOAS, or by the pages' addresses through dmabuf_import,
 * described in the heap. The base's mapper takes the rest: memfds, and dma-bufs at the IOVA the
 * client asks for.
 */
static int
_dma_map(void *XNVME_UNUSED(arg), int fd, const struct upcie_ipc_dma_map *cmd, uint8_t aspace,
	 enum upcie_ipc_iova_policy policy, uint64_t *iova, uint64_t *desc_offset,
	 uint64_t *cookie)
{
	const struct hostmem_shared_desc *desc;
	struct ipc_map *map;
	int err;

	map = calloc(1, sizeof(*map));
	if (!map) {
		return -ENOMEM;
	}

	if (!(cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) ||
	    (policy == UPCIE_IPC_IOVA_POLICY_VA)) {
		if (!g_upcie_ipc_base_ops.dma_map) {
			free(map);
			return -EOPNOTSUPP;
		}
		err = g_upcie_ipc_base_ops.dma_map(g_upcie_ipc_base_ops.arg, fd, cmd, aspace,
						   policy, iova, desc_offset, &map->base_cookie);
		if (err) {
			free(map);
			return err;
		}
		*cookie = (uint64_t)(uintptr_t)map;

		return 0;
	}

	if (cmd->offset || (cmd->hdr.dev_index >= g_upcie_ipc_nctrlrs)) {
		free(map);
		return -EINVAL;
	}

	err = _dma_register(map, fd, cmd);
	if (err) {
		free(map);
		return err;
	}

	*desc_offset = map->regs[cmd->hdr.dev_index].desc_offset;
	desc = (const void *)((char *)g_upcie_rte.mem.dmem->base_va + *desc_offset);
	err = hostmem_shared_desc_addr(desc, 0, 1, iova);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_shared_desc_addr(); err(%d)", err);
		_dma_unregister(map);
		free(map);
		return err;
	}
	_dma_count(map, 1);
	*cookie = (uint64_t)(uintptr_t)map;

	return 0;
}

static int
_dma_unmap(void *XNVME_UNUSED(arg), const struct upcie_server_map *map)
{
	struct ipc_map *ours = (void *)(uintptr_t)map->cookie;
	struct upcie_server_map base;
	int err = 0;

	/* A mapping the client made through the passed address space, and reported */
	if (!ours) {
		return g_upcie_ipc_base_ops.dma_unmap
			       ? g_upcie_ipc_base_ops.dma_unmap(g_upcie_ipc_base_ops.arg, map)
			       : 0;
	}

	if (ours->registered) {
		_dma_count(ours, -1);
		_dma_unregister(ours);
	} else if (g_upcie_ipc_base_ops.dma_unmap) {
		base = *map;
		base.cookie = ours->base_cookie;
		err = g_upcie_ipc_base_ops.dma_unmap(g_upcie_ipc_base_ops.arg, &base);
		if (err) {
			return err;
		}
	}
	free(ours);

	return err;
}

/* Answer what a controller's thread finished: `ret` is the reply's nbytes, or a negative errno */
static void
_answer(struct upcie_server_conn *conn, struct upcie_ipc_hdr *reply, int ret)
{
	int err;

	if (ret < 0) {
		err = upcie_server_done(&g_upcie_ipc_srv, conn, ret);
	} else {
		err = upcie_server_send(&g_upcie_ipc_srv, conn, reply, (uint32_t)ret, NULL, 0);
	}
	if (err) {
		XNVME_DEBUG("INFO: the answer was not sent; err(%d)", err);
	}
}

static int
_op_admin_cmd(struct ipc_ctrlr *c, uint32_t dev_index, struct nvme_ipc_admin_cmd *a)
{
	struct nvme_completion cpl = {0};
	int err;

	err = xnvme_be_upcie_cplane_serve_admin_cmd(c->dev, &a->cmd, &cpl);
	if ((err == -EAGAIN) || (err == -ETIMEDOUT)) {
		/* A late completion would answer the next command on the admin queue */
		pthread_mutex_lock(&g_upcie_ipc_srv.lock);
		g_upcie_ipc_srv.devs[dev_index].status.flags |= UPCIE_IPC_DEV_FLAG_FAILED;
		pthread_mutex_unlock(&g_upcie_ipc_srv.lock);
		return -ETIMEDOUT;
	}
	if (err) {
		return err;
	}
	a->cpl = cpl;

	return sizeof(*a);
}

static int
_op_qpair_create(struct ipc_cmd *cmd, struct ipc_ctrlr *c)
{
	struct nvme_ioqpair *out = &cmd->msg.alloc.qpair;
	struct nvme_server_qpair_hold *hold = &cmd->hold;
	size_t sq_offset = 0, cq_offset = 0, prp_offset = 0;
	struct nvme_qpair qp = {0};
	struct ipc_qpair *e;
	int err;

	xnvme_lock();
	err = xnvme_be_upcie_qpair_create(c->ctrl, &qp, hold->depth, &sq_offset, &cq_offset,
					  &prp_offset, hold->sq_iova, hold->cq_iova);
	xnvme_unlock();
	if (err) {
		nvme_server_qpair_unhold(hold);
		return err;
	}

	if (qp.qid >= c->nqpairs) {
		XNVME_DEBUG("FAILED: qid(%u) beyond the %u entries", qp.qid, c->nqpairs);
		xnvme_lock();
		err = xnvme_be_upcie_qpair_delete(c->ctrl, &qp, sq_offset, cq_offset, prp_offset);
		xnvme_unlock();
		if (!err) {
			nvme_server_qpair_unhold(hold);
		}
		return -EIO;
	}

	pthread_mutex_lock(&g_upcie_ipc_lock);
	e = &c->qpairs[qp.qid];
	e->conn = cmd->conn;
	e->qp = qp;
	e->sq_offset = sq_offset;
	e->cq_offset = cq_offset;
	e->prp_offset = prp_offset;
	e->sq_held = hold->sq_held;
	e->cq_held = hold->cq_held;
	pthread_mutex_unlock(&g_upcie_ipc_lock);
	hold->sq_held = NULL;
	hold->cq_held = NULL;

	out->sq_offset = sq_offset;
	out->cq_offset = cq_offset;
	out->prp_offset = prp_offset;
	out->qid = qp.qid;
	out->depth = qp.depth;
	out->_rsvd = 0;

	return (int)sizeof(cmd->msg.alloc);
}

/*
 * Delete queue pair `qid` of `conn` on the controller; callers run on the controller's thread
 *
 * @return 0, -ENOENT for a qid conn does not hold, -EIO for one whose delete failed before, or
 *         the delete's errno, after which the entry is stuck
 */
static int
_qpair_delete(struct ipc_ctrlr *c, struct upcie_server_conn *conn, uint32_t qid)
{
	struct ipc_qpair e;
	int err;

	pthread_mutex_lock(&g_upcie_ipc_lock);
	if (!qid || (qid >= c->nqpairs) || (c->qpairs[qid].conn != conn)) {
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		return -ENOENT;
	}
	if (c->qpairs[qid].stuck) {
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		return -EIO;
	}
	e = c->qpairs[qid];
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	xnvme_lock();
	err = xnvme_be_upcie_qpair_delete(c->ctrl, &e.qp, e.sq_offset, e.cq_offset, e.prp_offset);
	xnvme_unlock();

	pthread_mutex_lock(&g_upcie_ipc_lock);
	if (err) {
		c->qpairs[qid].stuck = 1;
	} else {
		memset(&c->qpairs[qid], 0, sizeof(c->qpairs[qid]));
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	/* The controller no longer reaches the placed queues */
	if (!err && e.sq_held) {
		upcie_server_region_put(e.sq_held);
	}
	if (!err && e.cq_held) {
		upcie_server_region_put(e.cq_held);
	}

	return err;
}

static void
_cmd_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	struct ipc_cmd *cmd = arg;
	const uint32_t dev_index = cmd->msg.hdr.dev_index;
	struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[dev_index];
	int ret;

	switch (cmd->msg.nvme.op) {
	case NVME_IPC_OP_ADMIN_CMD:
		ret = _op_admin_cmd(c, dev_index, &cmd->msg.admin);
		break;
	case NVME_IPC_OP_QPAIR_ALLOC:
		ret = _op_qpair_create(cmd, c);
		break;
	case NVME_IPC_OP_QPAIR_FREE:
		ret = _qpair_delete(c, cmd->conn, cmd->msg.free.qid);
		ret = ret ? ret : (int)sizeof(cmd->msg.free.hdr);
		break;
	default:
		ret = -ENOSYS;
		break;
	}

	_answer(cmd->conn, &cmd->msg.hdr, ret);
}

/*
 * The domain's handle: answer NVME_IPC_OP_CTRLR and what is refused at once, and hand the rest
 * to the controller's thread
 */
static int
_handle(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	size_t buf_nbytes, int *XNVME_UNUSED(fds), uint32_t XNVME_UNUSED(nfds),
	int *XNVME_UNUSED(reply_fds), uint32_t *XNVME_UNUSED(reply_nfds))
{
	struct nvme_ipc_hdr *hdr = (void *)msg;
	struct ipc_cmd *cmd = &_ipc_conn(conn)->cmd;
	size_t nbytes;
	int err;

	if ((msg->nbytes < sizeof(*hdr)) || (msg->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
		return -EINVAL;
	}
	err = upcie_server_dev_check(&g_upcie_ipc_srv, conn, msg->dev_index);
	if (err) {
		return err;
	}
	if ((hdr->op != NVME_IPC_OP_CTRLR) && conn->mediated) {
		return -EPERM;
	}

	memset(&cmd->hold, 0, sizeof(cmd->hold));
	switch (hdr->op) {
	case NVME_IPC_OP_CTRLR: {
		struct nvme_ipc_ctrlr *r = (void *)msg;

		if (buf_nbytes < sizeof(*r)) {
			return -EINVAL;
		}
		r->base = g_upcie_ipc_ctrlrs[msg->dev_index].ctrl->base;
		return sizeof(*r);
	}
	case NVME_IPC_OP_ADMIN_CMD:
		nbytes = sizeof(cmd->msg.admin);
		if (msg->nbytes < nbytes) {
			return -EINVAL;
		}
		/* The queues are the server's to create and delete */
		switch (((const struct nvme_ipc_admin_cmd *)msg)->cmd.opc) {
		case 0x00: ///< Delete I/O Submission Queue
		case 0x01: ///< Create I/O Submission Queue
		case 0x04: ///< Delete I/O Completion Queue
		case 0x05: ///< Create I/O Completion Queue
		case 0x7C: ///< Doorbell Buffer Config
			return -EPERM;
		}
		break;
	case NVME_IPC_OP_QPAIR_ALLOC:
		err = nvme_server_qpair_hold(&g_upcie_ipc_ns, conn, msg->dev_index, msg,
					     &cmd->hold);
		if (err) {
			return err;
		}
		nbytes = sizeof(cmd->msg.alloc);
		break;
	case NVME_IPC_OP_QPAIR_FREE:
		nbytes = sizeof(cmd->msg.free);
		if (msg->nbytes < nbytes) {
			return -EINVAL;
		}
		break;
	default:
		return -ENOSYS;
	}

	memcpy(&cmd->msg, msg, nbytes);
	cmd->conn = conn;
	err = xnvme_be_upcie_cplane_serve_post((int)msg->dev_index, _cmd_work, cmd);
	if (err) {
		nvme_server_qpair_unhold(&cmd->hold);
		return err;
	}

	return -EINPROGRESS;
}

/* Finish the client's release when its last controller has */
static void
_release_part_done(struct upcie_server_conn *conn, int failed)
{
	struct ipc_conn *ic = _ipc_conn(conn);
	int last;

	pthread_mutex_lock(&g_upcie_ipc_lock);
	ic->rel_failed |= failed;
	last = !--ic->rel_pending;
	failed = ic->rel_failed;
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	if (last) {
		int err = upcie_server_done(&g_upcie_ipc_srv, conn, failed ? -EIO : 0);

		if (err && (err != -EPIPE)) {
			XNVME_DEBUG("FAILED: upcie_server_done(release); err(%d)", err);
		}
	}
}

static void
_release_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	struct ipc_release *rel = arg;
	struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[rel->dev_index];
	int failed = 0;

	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		int held;

		pthread_mutex_lock(&g_upcie_ipc_lock);
		held = (c->qpairs[qid].conn == rel->conn) && !c->qpairs[qid].stuck;
		pthread_mutex_unlock(&g_upcie_ipc_lock);

		if (held && _qpair_delete(c, rel->conn, qid)) {
			failed = 1;
		}
	}

	_release_part_done(rel->conn, failed);
}

/*
 * Delete the client's queue pairs on each controller's thread; the last to finish ends the
 * release. A failed delete has the base stop the controller before it frees the client's memory.
 */
static int
_release(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn)
{
	struct ipc_conn *ic = _ipc_conn(conn);
	uint32_t devs[XNVME_CPLANE_MAX_CTRLRS];
	uint32_t ndevs = 0;
	int last = 0;

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		const struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[i];

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			if ((c->qpairs[qid].conn == conn) && !c->qpairs[qid].stuck) {
				devs[ndevs++] = i;
				break;
			}
		}
	}
	ic->rel_pending = (int)ndevs;
	ic->rel_failed = 0;
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	if (!ndevs) {
		return 0;
	}

	for (uint32_t i = 0; i < ndevs; ++i) {
		ic->rel[devs[i]] = (struct ipc_release){.conn = conn, .dev_index = devs[i]};
		if (!xnvme_be_upcie_cplane_serve_post((int)devs[i], _release_work,
						      &ic->rel[devs[i]])) {
			continue;
		}
		XNVME_DEBUG("FAILED: posting the release of controller %u", devs[i]);

		pthread_mutex_lock(&g_upcie_ipc_lock);
		ic->rel_failed = 1;
		last = !--ic->rel_pending;
		pthread_mutex_unlock(&g_upcie_ipc_lock);
	}

	/* Every part that was posted had finished, so none of them ends the release */
	if (last) {
		return -EIO;
	}

	return -EINPROGRESS;
}

/*
 * A controller that may still reach the client's memory cannot be stopped for one client
 * alone, so the base clears Bus Master Enable
 */
static int
_stop(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn, uint32_t dev_index)
{
	const struct ipc_ctrlr *c;
	int err = 0;

	if (dev_index >= g_upcie_ipc_nctrlrs) {
		return 0;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		if ((c->qpairs[qid].conn == conn) && c->qpairs[qid].stuck) {
			err = -EIO;
			break;
		}
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	return err;
}

/* Forget the client in the queue pairs whose delete failed; they keep their qids and memory */
static void
_released(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn)
{
	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[i];

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			if (c->qpairs[qid].conn == conn) {
				c->qpairs[qid].conn = NULL;
			}
		}
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);
}

/* HOMI cannot yet set a controller up again after a reset */
static int
_reset(void *XNVME_UNUSED(arg), uint32_t XNVME_UNUSED(dev_index))
{
	return -ENOSYS;
}

/*
 * Export a range of a controller's doorbells, as nvme_server_region_export() does: from SQ0TDBL to
 * the end of the page holding the last doorbell of the queues the controller allocated. The
 * range holds every client's doorbells, since the dma-buf outlives the queues the client holds.
 */
static int
_region_export(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn),
	       uint32_t dev_index, uint32_t index, uint64_t offset, uint64_t nbytes, int *fd)
{
	struct nvme_controller *ctrl;
	uint32_t qid_max;
	uint64_t end;
	int err;

	if (dev_index >= g_upcie_ipc_nctrlrs) {
		return -ENODEV;
	}
	ctrl = g_upcie_ipc_ctrlrs[dev_index].ctrl;
	qid_max = XNVME_MAX(ctrl->base.nsqa, ctrl->base.ncqa);
	end = (nvme_reg_cqhdbl(ctrl->base.cap, qid_max) + 4 + 4095) & ~(uint64_t)4095;
	if ((index != VFIO_PCI_BAR0_REGION_INDEX) || (offset < NVME_REG_SQ0TDBL) ||
	    (offset > end) || (nbytes > end - offset)) {
		return -EACCES;
	}

	err = upcie_device_region_export(&ctrl->dev, index, offset, nbytes);
	if (err < 0) {
		XNVME_DEBUG("FAILED: upcie_device_region_export(); err(%d)", err);
		return err;
	}
	*fd = err;

	return 0;
}

static int
_status(void *XNVME_UNUSED(arg), void *buf, size_t nbytes)
{
	struct nvme_ipc_status *st = buf;
	struct nvme_ipc_status_ctrlr *entries = (void *)(st + 1);
	size_t need = sizeof(*st) + g_upcie_ipc_nctrlrs * sizeof(*entries);

	if (nbytes < need) {
		return -EMSGSIZE;
	}
	st->nctrlrs = g_upcie_ipc_nctrlrs;
	st->ctrlr_nbytes = sizeof(*entries);

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		const struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[i];
		uint32_t n = 0;

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			n += c->qpairs[qid].conn ? 1 : 0;
		}
		entries[i].nsqa = c->ctrl->base.nsqa;
		entries[i].ncqa = c->ctrl->base.ncqa;
		entries[i].nqpairs = n;
		entries[i].ndmabufs = c->ndmabufs;
		entries[i]._rsvd = 0;
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	return (int)need;
}

/* The server's own uid is a client, root an observer, and nobody else is admitted */
static enum upcie_server_admit
_admit(void *XNVME_UNUSED(arg), const struct ucred *cred)
{
	if (cred->uid == geteuid()) {
		return UPCIE_SERVER_ADMIT_FULL;
	}

	return cred->uid ? UPCIE_SERVER_ADMIT_REFUSE : UPCIE_SERVER_ADMIT_OBSERVER;
}

static void
_ctrlrs_free(void)
{
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		free(g_upcie_ipc_ctrlrs[i].qpairs);
	}
	memset(g_upcie_ipc_ctrlrs, 0, sizeof(g_upcie_ipc_ctrlrs));
	g_upcie_ipc_nctrlrs = 0;
}

int
xnvme_be_upcie_ipc_serve_start(struct xnvme_dev **devs, int ndevs, uint32_t homi_id,
			       uint64_t desc_offset)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	char path[sizeof(srv->path)];
	int err;

	if (g_upcie_ipc_alive) {
		return -EBUSY;
	}
	if (!devs || (ndevs < 1) || (ndevs > XNVME_CPLANE_MAX_CTRLRS) ||
	    !g_upcie_rte.aspace_alive || !g_upcie_rte.mem.heap_alive) {
		return -EINVAL;
	}

	err = upcie_server_init(srv);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_init(); err(%d)", err);
		return err;
	}

	srv->heap = &g_upcie_rte.mem.heap;
	srv->heap_desc_offset = desc_offset;
	srv->domain = (struct upcie_server_domain){
		.name = NVME_IPC_DOMAIN_NAME " 1",
		.handle = _handle,
		.heap_alloc = _heap_alloc,
		.heap_free = _heap_free,
		.heap_used = _heap_used,
		.release = _release,
		.released = _released,
		.stop = _stop,
		.reset = _reset,
		.region_export = _region_export,
		.status = _status,
		.status_nbytes = (uint32_t)(sizeof(struct nvme_ipc_status) +
					    (size_t)ndevs * sizeof(struct nvme_ipc_status_ctrlr)),
	};
	srv->admit = _admit;
	g_upcie_ipc_ns.srv = srv;

	for (int i = 0; i < ndevs; ++i) {
		struct xnvme_be_upcie_state *state = &xnvme_be_state(devs[i])->upcie_state;

		snprintf(g_upcie_ipc_uris[i], sizeof(g_upcie_ipc_uris[i]), "%s",
			 devs[i]->ident.uri);
		g_upcie_ipc_ctrlrs[i].dev = devs[i];
		g_upcie_ipc_ctrlrs[i].ctrl = state->ctrlr->ctrl;
		g_upcie_ipc_ctrlrs[i].nqpairs = nvme_server_nqpairs(state->ctrlr->ctrl);
		g_upcie_ipc_ctrlrs[i].qpairs =
			calloc(g_upcie_ipc_ctrlrs[i].nqpairs, sizeof(struct ipc_qpair));
		g_upcie_ipc_nctrlrs = (uint32_t)i + 1;
		if (!g_upcie_ipc_ctrlrs[i].qpairs) {
			_ctrlrs_free();
			upcie_server_term(srv);
			return -ENOMEM;
		}

		err = upcie_server_dev_add(srv, &state->ctrlr->ctrl->dev);
		if (err != i) {
			XNVME_DEBUG("FAILED: upcie_server_dev_add(%s); err(%d)",
				    devs[i]->ident.uri, err);
			_ctrlrs_free();
			upcie_server_term(srv);
			return (err < 0) ? err : -EIO;
		}
	}

	upcie_server_use_aspace(srv, &g_upcie_rte.aspace, UPCIE_IPC_IOVA_POLICY_VA, 1);
	g_upcie_ipc_base_ops = srv->ops;
	srv->ops.dma_map = _dma_map;
	srv->ops.dma_unmap = _dma_unmap;
	srv->ops.arg = NULL;

	xnvme_be_upcie_ipc_serve_path(homi_id, path, sizeof(path));
	err = upcie_server_listen(srv, path);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_listen(%s); err(%d)", path, err);
		upcie_server_term(srv);
		_ctrlrs_free();
		return err;
	}

	g_upcie_ipc_alive = 1;

	return 0;
}

int
xnvme_be_upcie_ipc_serve_pollfds(struct pollfd *pfds, int max)
{
	if (!g_upcie_ipc_alive) {
		return 0;
	}

	return upcie_server_pollfds(&g_upcie_ipc_srv, pfds, max);
}

void
xnvme_be_upcie_ipc_serve_step(int fd, short revents)
{
	if (g_upcie_ipc_alive) {
		upcie_server_step(&g_upcie_ipc_srv, fd, revents);
	}
}

void
xnvme_be_upcie_ipc_serve_counts(uint32_t dev_index, uint32_t *nclients, uint32_t *nclients_ctrlr,
				uint32_t *nqpairs)
{
	*nclients = 0;
	*nclients_ctrlr = 0;
	*nqpairs = 0;
	if (!g_upcie_ipc_alive || (dev_index >= g_upcie_ipc_nctrlrs)) {
		return;
	}

	pthread_mutex_lock(&g_upcie_ipc_srv.lock);
	for (uint32_t i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		const struct upcie_server_conn *conn = &g_upcie_ipc_srv.conns[i];

		if ((conn->sock < 0) || conn->observer) {
			continue;
		}
		*nclients += 1;
		*nclients_ctrlr += (conn->devs >> dev_index) & 1;
	}
	pthread_mutex_unlock(&g_upcie_ipc_srv.lock);

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t qid = 1; qid < g_upcie_ipc_ctrlrs[dev_index].nqpairs; ++qid) {
		*nqpairs += g_upcie_ipc_ctrlrs[dev_index].qpairs[qid].conn ? 1 : 0;
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);
}

void
xnvme_be_upcie_ipc_serve_stop(void)
{
	if (!g_upcie_ipc_alive) {
		return;
	}

	/* Waits for the releases owed to the controllers' threads, which still run */
	upcie_server_term(&g_upcie_ipc_srv);
	_ctrlrs_free();
	g_upcie_ipc_alive = 0;
}

#endif /* XNVME_BE_UPCIE_ENABLED */
