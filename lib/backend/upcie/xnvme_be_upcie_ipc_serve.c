// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The listener of the uPCIe device server protocol: uPCIe's server base answers version,
 * admission, device information, region information, the heap, mappings and status for the
 * controllers HOMI holds, and the NVMe domain below answers the commands of uPCIe's
 * nvme_ipc_msg.h. It runs on the thread that calls xnvme_cplane_serve().
 *
 * A command that submits an admin command is answered from the controller's thread, which owns
 * the admin queue, never under the base's lock. Locks are taken in the order: the base's lock,
 * g_upcie_ipc_lock, g_upcie_rte.mem.lock; xnvme_lock(), which serialises the admin queue, is
 * taken without either of the first two, and before g_upcie_rte.mem.lock.
 *
 * A process that serves its own controllers runs the same server without a socket and without
 * controller threads: its one client connects with upcie_server_connect_local(), and handle and
 * release complete on the thread that steps, under the base's lock. The base's lock then
 * serialises the admin queues, and xnvme_lock() is not taken, since a thread in
 * xnvme_buf_alloc() holds it while it waits for the client's lock.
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
/* Whether no controller threads run, so handle and release complete on the thread that steps */
static int g_upcie_ipc_threadless;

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
	int stuck;  ///< Its delete failed, so the controller may still reach its memory
	int lost;   ///< A reset took it from the controller, which reaches none of its memory
	int orphan; ///< Its client is gone; conn stays set while the regions under it are held
};

/*
 * The Asynchronous Event Request HOMI keeps in flight on a controller; guarded as its admin queue
 */
struct ipc_aer {
	struct nvme_completion cpl; ///< The completion cpl_other took, while 'done'
	int done;                   ///< Whether 'cpl' waits to be handled
	int inflight;               ///< Whether the request is submitted and not completed
	int held;                   ///< Whether 'cid' is held from the admin queue's pool
	uint16_t cid;
	size_t buf_offset; ///< Heap memory for Identify and the log pages
	int buf_alive;
};

/*
 * A served controller, by its device index; ctrl is NULL for an index no controller has
 */
struct ipc_ctrlr {
	struct nvme_controller *ctrl;
	struct ipc_qpair *qpairs; ///< By qid, nqpairs of them
	uint32_t nqpairs;
	uint32_t ndmabufs; ///< Dma-bufs of DMA_MAP it reaches
	struct ipc_aer aer;
	struct nvme_qpair
		*sync; ///< The serving process's own queue pair, created again on a reset
	size_t sync_sq_offset;
	size_t sync_cq_offset;
	uint32_t generation; ///< The resets since the controller was added
	int gone;            ///< xnvme_be_upcie_ipc_serve_ctrlr_gone() has run for it
	int busy;            ///< Gone while it may still DMA, so closed once the base has ended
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
static uint32_t g_upcie_ipc_nctrlrs;     ///< One past the highest index a controller has
static uint64_t g_upcie_ipc_desc_offset; ///< The heap's description, served without a socket
static int g_upcie_ipc_desc_alive;
static struct ipc_conn g_upcie_ipc_conns[UPCIE_SERVER_CONNS_MAX];

/* Guards g_upcie_ipc_ctrlrs[].qpairs and the release counts */
static pthread_mutex_t g_upcie_ipc_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * Set by xnvme_be_upcie_ipc_serve_stop(), under g_upcie_ipc_lock, before upcie_server_term(); a
 * removal that starts after it returns -ENODEV and calls nothing of the base
 */
static int g_upcie_ipc_stopping;
/* The calls of xnvme_be_upcie_ipc_serve_ctrlr_gone() running, which the stop waits for */
static uint32_t g_upcie_ipc_gone_running;
static pthread_cond_t g_upcie_ipc_gone_cond = PTHREAD_COND_INITIALIZER;

static struct ipc_conn *
_ipc_conn(const struct upcie_server_conn *conn)
{
	return &g_upcie_ipc_conns[conn - g_upcie_ipc_srv.conns];
}

/* Serialise the admin queue against the controllers' threads; see the locking above */
static void
_aq_lock(void)
{
	if (!g_upcie_ipc_threadless) {
		xnvme_lock();
	}
}

static void
_aq_unlock(void)
{
	if (!g_upcie_ipc_threadless) {
		xnvme_unlock();
	}
}

/* The controllers served, one bit per index */
static uint64_t
_ctrlrs_mask(void)
{
	uint64_t mask = 0;

	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		const struct nvme_controller *ctrl = g_upcie_ipc_ctrlrs[i].ctrl;

		mask |= (ctrl && !ctrl->removed) ? (1ULL << i) : 0;
	}

	return mask;
}

void
xnvme_be_upcie_ipc_serve_path(uint32_t homi_id, char *path, size_t nbytes)
{
	snprintf(path, nbytes, "/tmp/xnvme-homi-%u-upcie.sock", homi_id);
}

/*
 * The heap is HOMI's, which this thread and the controllers' threads allocate from under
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

/* Every registration, also through a controller removed since, which lowered g_upcie_ipc_nctrlrs
 */
static void
_dma_unregister(struct ipc_map *map)
{
	for (uint32_t i = 0; i < XNVME_CPLANE_MAX_CTRLRS; ++i) {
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
	const uint32_t access =
		cmd->flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
	uint32_t first = cmd->hdr.dev_index;
	int err;

	err = xnvme_be_upcie_cplane_serve_register_mem(fd, cmd->size, cmd->page_size, access,
						       g_upcie_ipc_uris[first], &map->regs[first]);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_serve_register_mem(); err(%d)", err);
		return err;
	}
	map->registered = 1ULL << first;

	/* Only a registration in a region is installed per device; the IOAS and the
	 * untranslated modes reach every controller through the one registration */
	if (map->regs[first].region < 0) {
		map->reaches = _ctrlrs_mask();
		return 0;
	}

	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		if ((i == first) || !g_upcie_ipc_ctrlrs[i].ctrl ||
		    g_upcie_ipc_ctrlrs[i].ctrl->removed) {
			continue;
		}
		err = xnvme_be_upcie_cplane_serve_register_mem(
			fd, cmd->size, cmd->page_size, access, g_upcie_ipc_uris[i], &map->regs[i]);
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
 * A dma-buf at an IOVA the server chooses, or where no IOMMU translates, is registered by
 * xnvme_be_upcie_cplane_serve_register_mem(): into the IOAS, or by the pages' addresses through
 * dmabuf_import, described in the heap. The base's mapper takes the rest: memfds, and dma-bufs at
 * the IOVA the client asks for.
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

	if (cmd->offset || (cmd->hdr.dev_index >= g_upcie_ipc_nctrlrs) ||
	    !g_upcie_ipc_ctrlrs[cmd->hdr.dev_index].ctrl) {
		free(map);
		return -EINVAL;
	}

	err = _dma_register(map, fd, cmd);
	if (err) {
		free(map);
		return err;
	}

	*desc_offset = map->regs[cmd->hdr.dev_index].desc_offset;
	/* The heap's own dmamem: a process serving itself points g_upcie_rte.mem.dmem at its
	 * client */
	desc = (const void *)((char *)g_upcie_rte.aspace.mem.dmem.base_va + *desc_offset);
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

/* The bytes of the log page `lid` read for an event; 0 for a page the client reads itself */
static uint32_t
_aer_log_nbytes(uint8_t lid)
{
	switch (lid) {
	case 0x01: ///< Error Information, the newest entry
		return 64;
	case 0x02: ///< SMART / Health Information
	case 0x03: ///< Firmware Slot Information
		return 512;
	case 0x04: ///< Changed Namespace List
		return 4096;
	default:
		return 0;
	}
}

/* The admin queue's cpl_other: take the completion of the Asynchronous Event Request */
static void
_aer_cpl(void *arg, const struct nvme_completion *cpl)
{
	struct ipc_ctrlr *c = arg;

	if (!c->aer.inflight || (cpl->cid != c->aer.cid)) {
		XNVME_DEBUG("INFO: dropping the completion of cid(%u)", cpl->cid);
		return;
	}
	c->aer.cpl = *cpl;
	c->aer.done = 1;
	c->aer.inflight = 0;
}

/* Submit the Asynchronous Event Request without waiting for it; under the admin queue's lock */
static void
_aer_submit(struct ipc_ctrlr *c)
{
	struct nvme_command cmd = {0};

	cmd.opc = XNVME_SPEC_ADMIN_ASYNCHRONOUS_EVENT_REQUEST_OPCODE;
	cmd.cid = c->aer.cid;
	nvme_qpair_enqueue(&c->ctrl->aq, &cmd);
	nvme_qpair_sqdb_update(&c->ctrl->aq);
	c->aer.inflight = 1;
}

/*
 * Take the completions waiting on the admin queue, as nvme_qpair_reap_cid() passes them over,
 * without waiting for one; under the admin queue's lock
 */
static void
_aq_poll(struct ipc_ctrlr *c)
{
	struct nvme_qpair *aq = &c->ctrl->aq;

	for (;;) {
		const volatile struct nvme_completion *cqe =
			&((struct nvme_completion *)aq->cq)[aq->head];
		struct nvme_completion cpl;

		if (((cqe->status & 0x1) != aq->phase) || nvme_qpair_reap_cpl(aq, 1, &cpl)) {
			return;
		}
		if (aq->rpool && (cpl.cid < NVME_REQUEST_POOL_LEN) &&
		    aq->rpool->reqs[cpl.cid].timedout) {
			nvme_request_free(aq->rpool, cpl.cid);
		} else if (aq->cpl_other) {
			aq->cpl_other(aq->cpl_other_arg, &cpl);
		}
	}
}

/*
 * Enable the events the controller supports and keep an Asynchronous Event Request in flight
 *
 * Without it, the controller serves without events; that is not an error of the controller.
 */
static void
_aer_start(struct ipc_ctrlr *c)
{
	/* Each of these OAES bits enables its notice at the same bit of the configuration */
	const uint32_t notices = XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_NSAN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_FAN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_ANACN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_PLEAN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_LSIAN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_EGEAN |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_NNSS |
				 XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_OAES_TTHR;
	const struct xnvme_spec_base_identify_controller *idfy;
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_request *req;
	uint32_t aec = 0;
	size_t buf_offset;
	int err;

	err = xnvme_be_upcie_heap_alloc(4096, 4096, &buf_offset);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_heap_alloc(); err(%d)", err);
		return;
	}
	idfy = dmamem_heap_at_va(&g_upcie_rte.mem.heap, buf_offset);

	_aq_lock();
	c->aer.buf_offset = buf_offset;
	c->aer.buf_alive = 1;
	cmd.opc = XNVME_SPEC_ADMIN_IDENTIFY_OPCODE;
	cmd.prp1 = dmamem_heap_at_iova(&g_upcie_rte.mem.heap, c->aer.buf_offset);
	cmd.cdw10 = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE;
	err = xnvme_be_upcie_ctrl_admin_sync(c->ctrl, &cmd, &cpl);
	if (err || (cpl.status >> 1)) {
		XNVME_DEBUG("FAILED: Identify; err(%d) status(0x%x)", err, cpl.status);
		_aq_unlock();
		return;
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.opc = XNVME_SPEC_ADMIN_GET_FEATURES_OPCODE;
	cmd.cdw10 = XNVME_SPEC_BASE_FEATURE_ASYNCHRONOUS_EVENT_CONFIGURATION;
	err = xnvme_be_upcie_ctrl_admin_sync(c->ctrl, &cmd, &cpl);
	if (!err && !(cpl.status >> 1)) {
		aec = cpl.cdw0;
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.opc = XNVME_SPEC_ADMIN_SET_FEATURES_OPCODE;
	cmd.cdw10 = XNVME_SPEC_BASE_FEATURE_ASYNCHRONOUS_EVENT_CONFIGURATION;
	cmd.cdw11 = aec | XNVME_SPEC_BASE_FEATURE_ASYNCHRONOUS_EVENT_CONFIGURATION_CDW11_SHCW |
		    (idfy->oaes & notices);
	err = xnvme_be_upcie_ctrl_admin_sync(c->ctrl, &cmd, &cpl);
	if (err || (cpl.status >> 1)) {
		XNVME_DEBUG("INFO: Set Features AEC(0x%x); err(%d) status(0x%x)", cmd.cdw11, err,
			    cpl.status);
	}

	req = nvme_request_alloc(c->ctrl->aq.rpool);
	if (!req) {
		XNVME_DEBUG("FAILED: nvme_request_alloc(); errno(%d)", errno);
		_aq_unlock();
		return;
	}
	c->aer.cid = req->cid;
	c->aer.held = 1;
	c->ctrl->aq.cpl_other = _aer_cpl;
	c->ctrl->aq.cpl_other_arg = c;
	_aer_submit(c);
	_aq_unlock();
}

/*
 * Run `fn` on `c` as a request runs on its admin queue: without controller threads, the base's
 * lock serialises the admin queues, and ctrlr_add and ctrlr_remove are called without it
 */
static void
_aer_run(void (*fn)(struct ipc_ctrlr *), struct ipc_ctrlr *c)
{
	int locked = 0;

	if (g_upcie_ipc_threadless) {
		locked = pthread_mutex_lock(&g_upcie_ipc_srv.lock);
		if (locked && (locked != EDEADLK)) {
			XNVME_DEBUG("FAILED: pthread_mutex_lock(); err(%d)", locked);
			return;
		}
	}
	fn(c);
	if (g_upcie_ipc_threadless && !locked) {
		pthread_mutex_unlock(&g_upcie_ipc_srv.lock);
	}
}

/*
 * Stop taking the request's completion and free its memory; the controller is closed next. All
 * under the admin queue's lock, as _aer_handle() reads c->aer under it on the controller's thread.
 */
static void
_aer_stop(struct ipc_ctrlr *c)
{
	_aq_lock();
	c->ctrl->aq.cpl_other = NULL;
	c->ctrl->aq.cpl_other_arg = NULL;
	if (c->aer.held && !c->aer.inflight) {
		nvme_request_free(c->ctrl->aq.rpool, c->aer.cid);
	}
	if (c->aer.buf_alive) {
		xnvme_be_upcie_heap_free(c->aer.buf_offset);
	}
	memset(&c->aer, 0, sizeof(c->aer));
	_aq_unlock();
}

/* An event to a client that agreed to messages shorter than it, without the log page */
static int
_notify_without_log(struct upcie_server *srv, struct upcie_server_conn *conn,
		    const struct upcie_ipc_hdr *msg)
{
	struct nvme_ipc_async_event ev;

	memcpy(&ev, msg, offsetof(struct nvme_ipc_async_event, log));
	ev.log_nbytes = 0;
	ev.hdr.hdr.nbytes = offsetof(struct nvme_ipc_async_event, log);

	return upcie_server_notice(srv, conn, &ev.hdr.hdr, 0);
}

/* Send the notice `msg` to each client attached to the controller */
static void
_notify(uint32_t dev_index, struct upcie_ipc_hdr *msg)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	int locked;

	/* Error-checking, so a caller under the base's lock gets EDEADLK */
	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		XNVME_DEBUG("FAILED: pthread_mutex_lock(); err(%d)", locked);
		return;
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		struct upcie_server_conn *conn = &srv->conns[i];
		int err;

		if ((conn->sock < 0) || conn->closing || !(conn->devs & (1ULL << dev_index))) {
			continue;
		}
		if ((msg->nbytes > conn->msg_nbytes_max) &&
		    (msg->nbytes >= offsetof(struct nvme_ipc_async_event, log)) &&
		    (((const struct nvme_ipc_hdr *)msg)->op == NVME_IPC_OP_ASYNC_EVENT)) {
			err = _notify_without_log(srv, conn, msg);
		} else {
			err = upcie_server_notice(srv, conn, msg, 0);
		}
		if (err) {
			XNVME_DEBUG("INFO: the notice was not sent to client(%d); err(%d)", i,
				    err);
		}
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}
}

/*
 * Handle a completed Asynchronous Event Request: read the log page it names, submit the request
 * again, and send the event to the clients
 *
 * A request that completed with an error status, as one aborted by a reset, is not submitted
 * again.
 */
static void
_aer_handle(struct ipc_ctrlr *c, uint32_t dev_index)
{
	struct nvme_ipc_async_event ev = {0};
	struct nvme_completion cpl = {0};
	uint32_t nbytes;
	int err;

	_aq_lock();
	if (!c->aer.done) {
		_aq_unlock();
		return;
	}
	c->aer.done = 0;
	if (c->aer.cpl.status >> 1) {
		XNVME_DEBUG("INFO: Asynchronous Event Request status(0x%x); not submitted again",
			    c->aer.cpl.status);
		_aq_unlock();
		return;
	}
	ev.cdw0 = c->aer.cpl.cdw0;

	nbytes = _aer_log_nbytes((ev.cdw0 >> 16) & 0xFF);
	if (nbytes) {
		struct nvme_command cmd = {0};

		cmd.opc = XNVME_SPEC_ADMIN_GET_LOG_PAGE_OPCODE;
		cmd.nsid = 0xFFFFFFFF;
		cmd.prp1 = dmamem_heap_at_iova(&g_upcie_rte.mem.heap, c->aer.buf_offset);
		/* Retain Asynchronous Event, bit 15, is cleared */
		cmd.cdw10 = ((ev.cdw0 >> 16) & 0xFF) | ((nbytes / 4 - 1) << 16);
		err = xnvme_be_upcie_ctrl_admin_sync(c->ctrl, &cmd, &cpl);
		if (err || (cpl.status >> 1)) {
			XNVME_DEBUG("FAILED: Get Log Page; err(%d) status(0x%x)", err, cpl.status);
			nbytes = 0;
		}
		memcpy(ev.log, dmamem_heap_at_va(&g_upcie_rte.mem.heap, c->aer.buf_offset),
		       nbytes);
	}
	ev.log_nbytes = nbytes;
	_aer_submit(c);
	_aq_unlock();

	ev.hdr.hdr.op = UPCIE_IPC_OP_DOMAIN;
	ev.hdr.hdr.nbytes = offsetof(struct nvme_ipc_async_event, log) + nbytes;
	ev.hdr.hdr.dev_index = dev_index;
	ev.hdr.op = NVME_IPC_OP_ASYNC_EVENT;
	_notify(dev_index, &ev.hdr.hdr);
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

	_aq_lock();
	err = xnvme_be_upcie_ctrl_admin_sync(c->ctrl, &a->cmd, &cpl);
	_aq_unlock();
	if ((err == -EAGAIN) || (err == -ETIMEDOUT)) {
		/* A late completion would answer the next command on the admin queue */
		upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
		return -ETIMEDOUT;
	}
	if (err) {
		return err;
	}
	a->cpl = cpl;

	return sizeof(*a);
}

/* A command that did not complete: a late completion would answer the next command */
static int
_timed_out(int err, uint32_t dev_index)
{
	if ((err != -EAGAIN) && (err != -ETIMEDOUT)) {
		return 0;
	}
	upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);

	return 1;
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

	_aq_lock();
	err = xnvme_be_upcie_qpair_create(c->ctrl, &qp, hold->depth, &sq_offset, &cq_offset,
					  &prp_offset, hold->sq_iova, hold->cq_iova);
	_aq_unlock();
	if (err && (err != -EIO) && qp.qid && (qp.qid < c->nqpairs)) {
		/* The controller may still reach the queues, so the entry keeps them and the holds
		 */
		pthread_mutex_lock(&g_upcie_ipc_lock);
		e = &c->qpairs[qp.qid];
		e->conn = cmd->conn;
		e->qp = qp;
		e->sq_offset = sq_offset;
		e->cq_offset = cq_offset;
		e->prp_offset = prp_offset;
		e->sq_held = hold->sq_held;
		e->cq_held = hold->cq_held;
		e->stuck = 1;
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		hold->sq_held = NULL;
		hold->cq_held = NULL;
		return _timed_out(err, cmd->msg.hdr.dev_index) ? -ETIMEDOUT : err;
	}
	if (err) {
		nvme_server_qpair_unhold(hold);
		return _timed_out(err, cmd->msg.hdr.dev_index) ? -ETIMEDOUT : err;
	}

	if (qp.qid >= c->nqpairs) {
		XNVME_DEBUG("FAILED: qid(%u) beyond the %u entries", qp.qid, c->nqpairs);
		_aq_lock();
		err = xnvme_be_upcie_qpair_delete(c->ctrl, &qp, sq_offset, cq_offset, prp_offset);
		_aq_unlock();
		if (!err) {
			nvme_server_qpair_unhold(hold);
		}
		return -EIO;
	}

	pthread_mutex_lock(&g_upcie_ipc_lock);
	e = &c->qpairs[qp.qid];
	memset(e, 0, sizeof(*e));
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
 * Give back the memory and the qid of the entry at `qid`, let go of the regions under its queues
 * and clear it; only for queues the controller reaches no longer, as after a reset or a close
 */
static void
_qpair_forget(struct ipc_ctrlr *c, uint32_t qid)
{
	struct ipc_qpair e;

	pthread_mutex_lock(&g_upcie_ipc_lock);
	e = c->qpairs[qid];
	memset(&c->qpairs[qid], 0, sizeof(c->qpairs[qid]));
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	nvme_controller_io_qpair_free(c->ctrl, &e.qp, &g_upcie_rte.mem.heap, e.sq_offset,
				      e.cq_offset, e.prp_offset);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	if (e.sq_held) {
		upcie_server_region_put(e.sq_held);
	}
	if (e.cq_held) {
		upcie_server_region_put(e.cq_held);
	}
}

/*
 * Delete queue pair `qid` of `conn` on the controller; callers run on the controller's thread
 *
 * @return 0, -ENOENT for a qid conn does not hold, -EIO for one whose delete failed before,
 *         -ETIMEDOUT for a delete that did not complete, or the delete's errno; after an error the
 *         entry is stuck
 */
static int
_qpair_delete(struct ipc_ctrlr *c, struct upcie_server_conn *conn, uint32_t qid)
{
	struct ipc_qpair e;
	int err, lost;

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

	/* Read again under the admin queue's lock, which a reset that loses the queues holds */
	_aq_lock();
	pthread_mutex_lock(&g_upcie_ipc_lock);
	lost = c->qpairs[qid].lost;
	pthread_mutex_unlock(&g_upcie_ipc_lock);
	err = lost ? 0
		   : xnvme_be_upcie_qpair_delete(c->ctrl, &e.qp, e.sq_offset, e.cq_offset,
						 e.prp_offset);
	_aq_unlock();
	if (lost) {
		/* The controller holds the queues no longer, so there is nothing to delete */
		_qpair_forget(c, qid);
		return 0;
	}

	if (err && _timed_out(err, (uint32_t)(c - g_upcie_ipc_ctrlrs))) {
		err = -ETIMEDOUT;
	}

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

/* Run the command; returns the reply's nbytes, in cmd->msg, or a negative errno */
static int
_cmd_run(struct ipc_cmd *cmd)
{
	const uint32_t dev_index = cmd->msg.hdr.dev_index;
	struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[dev_index];
	int ret;

	/* Posted before the base refused what names the controller, and run after its removal */
	if (c->ctrl->removed) {
		nvme_server_qpair_unhold(&cmd->hold);
		return -ENODEV;
	}

	switch (cmd->msg.nvme.op) {
	case NVME_IPC_OP_ADMIN_CMD:
		ret = _op_admin_cmd(c, dev_index, &cmd->msg.admin);
		break;
	case NVME_IPC_OP_QPAIR_ALLOC:
		ret = _op_qpair_create(cmd, c);
		break;
	case NVME_IPC_OP_QPAIR_FREE:
		ret = _qpair_delete(c, cmd->conn, cmd->msg.free.qid);
		ret = ret ? ret : (int)sizeof(cmd->msg.free);
		break;
	default:
		ret = -ENOSYS;
		break;
	}

	return ret;
}

static void
_cmd_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	struct ipc_cmd *cmd = arg;
	const uint32_t dev_index = cmd->msg.hdr.dev_index;

	/* Once answered, cmd is the connection's next command */
	_answer(cmd->conn, &cmd->msg.hdr, _cmd_run(cmd));
	_aer_handle(&g_upcie_ipc_ctrlrs[dev_index], dev_index);
}

/*
 * The domain's handle: answer NVME_IPC_OP_CTRLR and what is refused at once, and hand the rest
 * to the controller's thread, or run it here when no controller threads run
 *
 * Run here, under the base's lock, an admin command such as Format NVM holds every other request
 * of the process until it completes.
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
		/* Completes only on an event, so it would time out and fail the controller */
		case 0x0C: ///< Asynchronous Event Request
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
	if (g_upcie_ipc_threadless) {
		err = _cmd_run(cmd);
		_aer_handle(&g_upcie_ipc_ctrlrs[msg->dev_index], msg->dev_index);
		if (err < 0) {
			return err;
		}
		if ((size_t)err > buf_nbytes) {
			return -EMSGSIZE;
		}
		memcpy(msg, &cmd->msg, (size_t)err);

		return err;
	}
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

/* Delete the queue pairs `conn` holds on `c`; returns whether a delete failed */
static int
_release_ctrlr(struct ipc_ctrlr *c, struct upcie_server_conn *conn)
{
	int failed = 0;

	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		int held;

		pthread_mutex_lock(&g_upcie_ipc_lock);
		held = (c->qpairs[qid].conn == conn) && !c->qpairs[qid].stuck;
		pthread_mutex_unlock(&g_upcie_ipc_lock);

		if (held && _qpair_delete(c, conn, qid)) {
			failed = 1;
		}
	}

	return failed;
}

static void
_release_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	struct ipc_release *rel = arg;
	const uint32_t dev_index = rel->dev_index;

	/* Once done, rel may be the next release of the connection's slot */
	_release_part_done(rel->conn, _release_ctrlr(&g_upcie_ipc_ctrlrs[dev_index], rel->conn));
	_aer_handle(&g_upcie_ipc_ctrlrs[dev_index], dev_index);
}

/*
 * Delete the client's queue pairs on each controller's thread; the last to finish ends the
 * release. A failed delete, or a queue pair whose delete failed before, has the base stop the
 * controller before it frees the client's memory.
 */
static int
_release(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn)
{
	struct ipc_conn *ic = _ipc_conn(conn);
	uint32_t devs[XNVME_CPLANE_MAX_CTRLRS];
	uint32_t ndevs = 0;
	int stuck = 0, last = 0;

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[i];
		int held = 0;

		for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
			if (c->qpairs[qid].conn != conn) {
				continue;
			}
			c->qpairs[qid].orphan = 1;
			if (c->qpairs[qid].stuck) {
				stuck = 1;
			} else {
				held = 1;
			}
		}
		if (held) {
			devs[ndevs++] = i;
		}
	}
	ic->rel_pending = (int)ndevs;
	ic->rel_failed = stuck;
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	if (!ndevs) {
		return stuck ? -EIO : 0;
	}
	if (g_upcie_ipc_threadless) {
		int failed = stuck;

		for (uint32_t i = 0; i < ndevs; ++i) {
			failed |= _release_ctrlr(&g_upcie_ipc_ctrlrs[devs[i]], conn);
			_aer_handle(&g_upcie_ipc_ctrlrs[devs[i]], devs[i]);
		}

		return failed ? -EIO : 0;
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

/*
 * A client detaches from a controller only once it has handed back its queue pairs there. The
 * base returns -ENODEV for QPAIR_FREE on a removed controller, so the detach frees the queue pairs
 * the removal took from the controller.
 */
static int
_detach(void *XNVME_UNUSED(arg), struct upcie_server_conn *conn, uint32_t dev_index)
{
	struct ipc_ctrlr *c;
	int err = 0;

	if (dev_index >= g_upcie_ipc_nctrlrs) {
		return 0;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];

	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		int held, forget;

		pthread_mutex_lock(&g_upcie_ipc_lock);
		held = c->qpairs[qid].conn == conn;
		forget = held && c->gone && c->qpairs[qid].lost;
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		if (forget) {
			_qpair_forget(c, qid);
		} else if (held) {
			err = -EBUSY;
		}
	}

	return err;
}

/*
 * Forget the entries of `c` that the controller reaches no longer and no client hands back;
 * returns how many. A gone client's entry keeps conn until the base calls _released(), which it
 * does only once the regions under the entry's queues are let go, so orphan marks it.
 */
static int
_qpairs_forget(struct ipc_ctrlr *c)
{
	int n = 0;

	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		int forget;

		pthread_mutex_lock(&g_upcie_ipc_lock);
		forget = c->qpairs[qid].lost && (!c->qpairs[qid].conn || c->qpairs[qid].orphan);
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		if (forget) {
			_qpair_forget(c, qid);
			n += 1;
		}
	}

	return n;
}

/*
 * Reset the controller and set it up again, for DEVICE_RESET, which the base asks only when no
 * other client is attached to the controller, or when the controller failed. The clients' queue
 * pairs are lost with the reset, and each client attached is sent NVME_IPC_OP_CTRLR_RESET, to
 * hand them back with QPAIR_FREE. On the controller's thread, or with the base's lock for the
 * server of xnvme_be_upcie_ipc_serve_local_start().
 */
static int
_reset_ctrlr(uint32_t dev_index)
{
	struct nvme_ipc_ctrlr_reset notice = {0};
	struct ipc_ctrlr *c;
	uint8_t *bar0;
	uint64_t cap;
	int locked, err;

	if ((dev_index >= g_upcie_ipc_nctrlrs) || !g_upcie_ipc_ctrlrs[dev_index].ctrl ||
	    g_upcie_ipc_ctrlrs[dev_index].ctrl->removed) {
		return -ENODEV;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];

	_aer_run(_aer_stop, c);

	_aq_lock();
	/* The base clears Bus Master Enable for a release that failed, and frees the client's
	 * memory, which a stuck queue of the enabled controller may still name. The controller is
	 * disabled before Bus Master Enable is set again, without which it reads no command. */
	bar0 = c->ctrl->dev.func.bars[0].region;
	err = bar0 ? 0 : -EINVAL;
	if (!err && nvme_controller_shutdown_via_bar0(c->ctrl, bar0)) {
		XNVME_DEBUG("INFO: the shutdown of controller %u did not complete", dev_index);
	}
	err = err ? err : nvme_controller_reset_via_bar0(c->ctrl, bar0, &cap);
	err = err ? err : upcie_device_bus_master_set(&c->ctrl->dev, 1);
	err = err ? err : nvme_controller_reset(c->ctrl, &g_upcie_rte.mem.heap);
	if (!err && c->sync) {
		nvme_qpair_rewind(c->sync);
		err = nvme_controller_io_qpair_create_cmds(
			c->ctrl, c->sync,
			dmamem_heap_at_iova(&g_upcie_rte.mem.heap, c->sync_sq_offset),
			dmamem_heap_at_iova(&g_upcie_rte.mem.heap, c->sync_cq_offset));
	}
	_aq_unlock();
	if (err) {
		XNVME_DEBUG("FAILED: resetting controller %u; err(%d)", dev_index, err);
		upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
		return err;
	}

	/* A release that failed meanwhile cleared Bus Master Enable, possibly after the controller
	 * completed the commands above. The base stops a client's controllers under its lock, so
	 * under it the queue pairs are marked lost and Bus Master Enable is set again: a release
	 * before this has its clear undone, and a release after it finds no stuck queue pair */
	locked = pthread_mutex_lock(&g_upcie_ipc_srv.lock);
	if (locked && (locked != EDEADLK)) {
		XNVME_DEBUG("FAILED: pthread_mutex_lock(); err(%d)", locked);
		upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
		return -locked;
	}
	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		if (c->qpairs[qid].conn || c->qpairs[qid].stuck) {
			c->qpairs[qid].lost = 1;
			c->qpairs[qid].stuck = 0;
		}
	}
	c->generation += 1;
	notice.generation = c->generation;
	pthread_mutex_unlock(&g_upcie_ipc_lock);
	err = upcie_device_bus_master_set(&c->ctrl->dev, 1);
	if (!locked) {
		pthread_mutex_unlock(&g_upcie_ipc_srv.lock);
	}
	if (err) {
		XNVME_DEBUG("FAILED: setting Bus Master Enable of controller %u; err(%d)",
			    dev_index, err);
		upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
		return err;
	}

	/* Nobody hands back the queue pairs of a client that went, whose delete failed */
	if (_qpairs_forget(c)) {
		upcie_server_reclaim(&g_upcie_ipc_srv);
	}

	_aer_run(_aer_start, c);

	/* Before the notice: a client that takes it frees its queue pairs, and the base returns
	 * -EIO for that while the controller is marked failed */
	err = upcie_server_dev_recovered(&g_upcie_ipc_srv, dev_index);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_dev_recovered(%u); err(%d)", dev_index, err);
	}

	notice.hdr.hdr.op = UPCIE_IPC_OP_DOMAIN;
	notice.hdr.hdr.nbytes = sizeof(notice);
	notice.hdr.hdr.dev_index = dev_index;
	notice.hdr.op = NVME_IPC_OP_CTRLR_RESET;
	_notify(dev_index, &notice.hdr.hdr);

	return 0;
}

/*
 * The connection owed the answer to a DEVICE_RESET of the controller; the base marks it owed
 * under its lock, before it lets go of the lock it called _reset() under. A closing connection is
 * owed the end of its release, and owed_cmd keeps the last command it sent before.
 */
static struct upcie_server_conn *
_reset_owed(uint32_t dev_index)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	struct upcie_server_conn *conn = NULL;
	int locked;

	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		XNVME_DEBUG("FAILED: pthread_mutex_lock(); err(%d)", locked);
		return NULL;
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		struct upcie_server_conn *cand = &srv->conns[i];

		if (cand->owed && !cand->closing &&
		    (cand->owed_cmd.op == UPCIE_IPC_OP_DEVICE_RESET) &&
		    (cand->owed_cmd.dev_index == dev_index)) {
			conn = cand;
			break;
		}
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return conn;
}

static void
_reset_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	const uint32_t dev_index = (uint32_t)(uintptr_t)arg;
	struct upcie_server_conn *conn;
	int err;

	err = _reset_ctrlr(dev_index);
	conn = _reset_owed(dev_index);
	if (!conn) {
		XNVME_DEBUG("FAILED: no connection owed the reset of controller %u", dev_index);
		return;
	}
	err = upcie_server_done(&g_upcie_ipc_srv, conn, err);
	if (err && (err != -EPIPE)) {
		XNVME_DEBUG("FAILED: upcie_server_done(reset); err(%d)", err);
	}
}

/*
 * A reset waits for the controller's shutdown and ready, and for an admin command in flight, so
 * the controller's thread runs it, as it runs admin commands, and the base waits for the answer
 */
static int
_reset(void *XNVME_UNUSED(arg), uint32_t dev_index)
{
	if ((dev_index >= g_upcie_ipc_nctrlrs) || !g_upcie_ipc_ctrlrs[dev_index].ctrl ||
	    g_upcie_ipc_ctrlrs[dev_index].ctrl->removed) {
		return -ENODEV;
	}
	if (g_upcie_ipc_threadless) {
		return _reset_ctrlr(dev_index);
	}
	if (xnvme_be_upcie_cplane_serve_post((int)dev_index, _reset_work,
					     (void *)(uintptr_t)dev_index)) {
		XNVME_DEBUG("FAILED: posting the reset of controller %u", dev_index);
		return -EIO;
	}

	return -EINPROGRESS;
}

#define NVME_REG_CMBLOC 0x38
#define NVME_REG_CMBSZ 0x3C
#define NVME_REG_CMBMSC 0x50

/**
 * The BAR, offset and size of a controller's memory buffer, from CMBLOC and CMBSZ
 *
 * With CAP.CMBS set, both registers read as zero until CMBMSC.CRE is set, so it is set here as
 * the Linux driver sets it; CMBMSC.CMSE stays clear, so the controller takes an address in the
 * buffer as a bus address, as a peer device's DMA gives it.
 *
 * @return 0 on success; -ENOENT for a controller without a memory buffer
 */
static int
_cmb_range(struct nvme_controller *ctrl, uint32_t *bir, uint64_t *offset, uint64_t *nbytes)
{
	void *bar0 = ctrl->dev.func.bars[0].region;
	uint32_t cmbloc, cmbsz;
	uint64_t szu;

	if (!bar0) {
		return -ENOENT;
	}
	cmbsz = mmio_read32(bar0, NVME_REG_CMBSZ);
	if (!cmbsz && ((ctrl->base.cap >> 57) & 0x1)) {
		mmio_write32(bar0, NVME_REG_CMBMSC, 0x1);
		cmbsz = mmio_read32(bar0, NVME_REG_CMBSZ);
	}
	if (!(cmbsz >> 12)) {
		return -ENOENT;
	}
	cmbloc = mmio_read32(bar0, NVME_REG_CMBLOC);

	szu = 4096ULL << (4 * ((cmbsz >> 8) & 0xF));
	*bir = cmbloc & 0x7;
	*offset = (uint64_t)(cmbloc >> 12) * szu;
	*nbytes = (uint64_t)(cmbsz >> 12) * szu;

	return 0;
}

/*
 * Export a range of a controller's doorbells or of its memory buffer. The doorbells are exported
 * in any range from SQ0TDBL to the end of the page holding the last doorbell of the queues the
 * controller allocated. The range holds every client's doorbells,
 * since the dma-buf outlives the queues the client holds. The memory buffer is exported in any
 * range within the one CMBLOC and CMBSZ give, for a client to register as a peer's memory.
 */
static int
_region_export(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn),
	       uint32_t dev_index, uint32_t index, uint64_t offset, uint64_t nbytes, int *fd)
{
	struct nvme_controller *ctrl;
	uint64_t end, cmb_offset, cmb_nbytes;
	uint32_t qid_max, cmb_bir;
	int doorbells, cmb;
	int err;

	if ((dev_index >= g_upcie_ipc_nctrlrs) || !g_upcie_ipc_ctrlrs[dev_index].ctrl) {
		return -ENODEV;
	}
	ctrl = g_upcie_ipc_ctrlrs[dev_index].ctrl;
	qid_max = XNVME_MAX(ctrl->base.nsqa, ctrl->base.ncqa);
	end = (nvme_reg_cqhdbl(ctrl->base.cap, qid_max) + 4 + 4095) & ~(uint64_t)4095;
	doorbells = (index == VFIO_PCI_BAR0_REGION_INDEX) && (offset >= NVME_REG_SQ0TDBL) &&
		    (offset <= end) && (nbytes <= end - offset);
	cmb = !doorbells && !_cmb_range(ctrl, &cmb_bir, &cmb_offset, &cmb_nbytes) &&
	      (index == cmb_bir) && (offset >= cmb_offset) && nbytes &&
	      (offset - cmb_offset <= cmb_nbytes) &&
	      (nbytes <= cmb_nbytes - (offset - cmb_offset));
	if (!doorbells && !cmb) {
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

		memset(&entries[i], 0, sizeof(entries[i]));
		if (!c->ctrl) {
			continue;
		}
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
		if (g_upcie_ipc_ctrlrs[i].ctrl) {
			_aer_stop(&g_upcie_ipc_ctrlrs[i]);
		}
		free(g_upcie_ipc_ctrlrs[i].qpairs);
	}
	memset(g_upcie_ipc_ctrlrs, 0, sizeof(g_upcie_ipc_ctrlrs));
	g_upcie_ipc_nctrlrs = 0;
}

static int
_ctrlr_gone(uint32_t dev_index)
{
	struct ipc_ctrlr *c;
	int err, removed, failed;

	if ((dev_index >= g_upcie_ipc_nctrlrs) || !g_upcie_ipc_ctrlrs[dev_index].ctrl) {
		return -ENODEV;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];
	if (c->gone) {
		return 0;
	}
	c->gone = 1;
	_aer_stop(c);

	/* The controller stops its DMA before the clients are told and free their memory */
	_aq_lock();
	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = nvme_controller_close(c->ctrl, &g_upcie_rte.mem.heap);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
	c->ctrl->removed = 1;
	_aq_unlock();
	if (err) {
		XNVME_DEBUG("INFO: nvme_controller_close(%u); err(%d)", dev_index, err);
	}

	/* -EBUSY: Bus Master Enable could not be cleared, so the controller may still DMA. It
	 * stays a device of the base, failed, so that the base keeps the memory of its clients.
	 * The device stays open until the base has ended, since the base disables the device's
	 * interrupts through it, and the base's lock cannot be held from a removal through the
	 * close, as xnvme_lock() is not taken under it. */
	if (err == -EBUSY) {
		c->busy = 1;
		failed = upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
		if (failed) {
			XNVME_DEBUG("FAILED: upcie_server_dev_fail(%u); err(%d)", dev_index,
				    failed);
		}
		return 0;
	}

	/* The base disables the device's interrupts, so the device is closed after it */
	removed = upcie_server_dev_remove(&g_upcie_ipc_srv, dev_index);
	if (removed) {
		XNVME_DEBUG("FAILED: upcie_server_dev_remove(%u); err(%d)", dev_index, removed);
		return removed;
	}
	_aq_lock();
	upcie_aspace_device_close(&g_upcie_rte.aspace, &c->ctrl->dev);
	_aq_unlock();

	/* An attached client may write to its queues until it takes the notice, so its entries are
	 * freed when it detaches or goes */
	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		if (c->qpairs[qid].conn || c->qpairs[qid].stuck) {
			c->qpairs[qid].lost = 1;
			c->qpairs[qid].stuck = 0;
		}
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);
	if (_qpairs_forget(c)) {
		upcie_server_reclaim(&g_upcie_ipc_srv);
	}

	return 0;
}

int
xnvme_be_upcie_ipc_serve_ctrlr_gone(uint32_t dev_index)
{
	int err;

	/* A removal queued on a controller's thread may run after the stop began, as the threads
	 * run until the base has ended; the controller's owner then closes the controller */
	pthread_mutex_lock(&g_upcie_ipc_lock);
	if (!g_upcie_ipc_alive || g_upcie_ipc_stopping) {
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		return -ENODEV;
	}
	g_upcie_ipc_gone_running += 1;
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	err = _ctrlr_gone(dev_index);

	pthread_mutex_lock(&g_upcie_ipc_lock);
	g_upcie_ipc_gone_running -= 1;
	if (!g_upcie_ipc_gone_running) {
		pthread_cond_broadcast(&g_upcie_ipc_gone_cond);
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	return err;
}

static void
_gone_work(void *arg, struct xnvme_dev *XNVME_UNUSED(dev))
{
	const uint32_t dev_index = (uint32_t)(uintptr_t)arg;
	int err;

	err = xnvme_be_upcie_ipc_serve_ctrlr_gone(dev_index);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_ipc_serve_ctrlr_gone(%u); err(%d)", dev_index,
			    err);
	}
}

/*
 * The kernel asks for a device back, by vfio-pci's request interrupt. The controller's thread
 * removes it, since it may be in a command on the controller. The kernel asks again until the
 * device is closed, and a removal already done does nothing.
 */
static void
_dev_request(void *XNVME_UNUSED(arg), uint32_t dev_index,
	     struct upcie_device *XNVME_UNUSED(device))
{
	void *arg = (void *)(uintptr_t)dev_index;

	if (g_upcie_ipc_threadless) {
		_gone_work(arg, NULL);
		return;
	}
	if (xnvme_be_upcie_cplane_serve_post((int)dev_index, _gone_work, arg)) {
		XNVME_DEBUG("FAILED: posting the removal of controller %u", dev_index);
	}
}

/*
 * Whether CSTS reports Controller Fatal Status, or reads as all ones, as from a controller no
 * longer on the bus; with the admin queue's lock, which removes the controller
 */
static int
_csts_fatal(struct ipc_ctrlr *c)
{
	void *bar0 = c->ctrl->dev.func.bars[0].region;
	uint32_t csts;

	if (c->ctrl->removed || !bar0) {
		return 0;
	}
	csts = nvme_mmio_csts_read(bar0);

	return (csts == UINT32_MAX) || nvme_reg_csts_get_cfs(csts);
}

/* Set up the server around the heap; the caller adds the controllers and starts serving */
static int
_srv_init(uint64_t desc_offset)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	int err;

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
		.detach = _detach,
		.reset = _reset,
		.dev_request = _dev_request,
		.region_export = _region_export,
		.status = _status,
		.status_nbytes =
			(uint32_t)(sizeof(struct nvme_ipc_status) +
				   XNVME_CPLANE_MAX_CTRLRS * sizeof(struct nvme_ipc_status_ctrlr)),
	};
	srv->admit = _admit;
	g_upcie_ipc_ns.srv = srv;

	upcie_server_use_aspace(srv, &g_upcie_rte.aspace, UPCIE_IPC_IOVA_POLICY_VA, 1);
	g_upcie_ipc_base_ops = srv->ops;
	srv->ops.dma_map = _dma_map;
	srv->ops.dma_unmap = _dma_unmap;
	srv->ops.arg = NULL;

	return 0;
}

/* Every index upcie_server_dev_add() gives has an entry */
XNVME_STATIC_ASSERT(XNVME_CPLANE_MAX_CTRLRS >= UPCIE_SERVER_DEVS_MAX,
		    "g_upcie_ipc_ctrlrs must cover every device index of the server");

int
xnvme_be_upcie_ipc_serve_ctrlr_add(struct nvme_controller *ctrl, const char *uri)
{
	struct ipc_qpair *qpairs;
	uint32_t nqpairs;
	int index;

	if (!g_upcie_ipc_alive || !ctrl || !uri) {
		return -EINVAL;
	}

	nqpairs = nvme_server_nqpairs(ctrl);
	qpairs = calloc(nqpairs, sizeof(*qpairs));
	if (!qpairs) {
		return -ENOMEM;
	}

	index = upcie_server_dev_add(&g_upcie_ipc_srv, &ctrl->dev);
	if (index < 0) {
		XNVME_DEBUG("FAILED: upcie_server_dev_add(%s); err(%d)", uri, index);
		free(qpairs);
		return index;
	}

	pthread_mutex_lock(&g_upcie_ipc_lock);
	snprintf(g_upcie_ipc_uris[index], sizeof(g_upcie_ipc_uris[index]), "%s", uri);
	g_upcie_ipc_ctrlrs[index] = (struct ipc_ctrlr){
		.ctrl = ctrl,
		.qpairs = qpairs,
		.nqpairs = nqpairs,
	};
	g_upcie_ipc_nctrlrs = XNVME_MAX(g_upcie_ipc_nctrlrs, (uint32_t)index + 1);
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	_aer_run(_aer_start, &g_upcie_ipc_ctrlrs[index]);

	return index;
}

int
xnvme_be_upcie_ipc_serve_ctrlr_remove(uint32_t dev_index)
{
	struct ipc_ctrlr *c;
	int err, locked;

	if (!g_upcie_ipc_alive || (dev_index >= g_upcie_ipc_nctrlrs) ||
	    !g_upcie_ipc_ctrlrs[dev_index].ctrl) {
		return -ENODEV;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];
	/* The base holds a controller that may still DMA until xnvme_be_upcie_ipc_serve_stop() */
	if (c->busy) {
		return -EBUSY;
	}

	pthread_mutex_lock(&g_upcie_ipc_lock);
	for (uint32_t qid = 1; qid < c->nqpairs; ++qid) {
		if (c->qpairs[qid].conn || c->qpairs[qid].stuck || c->qpairs[qid].lost) {
			pthread_mutex_unlock(&g_upcie_ipc_lock);
			return -EBUSY;
		}
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	/* A controller removed by xnvme_be_upcie_ipc_serve_ctrlr_gone() is closed already */
	if (!c->ctrl->removed) {
		err = upcie_server_dev_remove(&g_upcie_ipc_srv, dev_index);
		if (err) {
			XNVME_DEBUG("FAILED: upcie_server_dev_remove(%u); err(%d)", dev_index,
				    err);
			return err;
		}
		_aer_run(_aer_stop, c);
	}

	/* Under the base's lock too, which xnvme_be_upcie_ipc_serve_poll() walks the entries
	 * under, as the caller frees the controller next */
	locked = pthread_mutex_lock(&g_upcie_ipc_srv.lock);
	if (locked && (locked != EDEADLK)) {
		XNVME_DEBUG("FAILED: pthread_mutex_lock(); err(%d)", locked);
		return -locked;
	}
	pthread_mutex_lock(&g_upcie_ipc_lock);
	free(c->qpairs);
	memset(c, 0, sizeof(*c));
	g_upcie_ipc_uris[dev_index][0] = '\0';
	while (g_upcie_ipc_nctrlrs && !g_upcie_ipc_ctrlrs[g_upcie_ipc_nctrlrs - 1].ctrl) {
		g_upcie_ipc_nctrlrs -= 1;
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);
	if (!locked) {
		pthread_mutex_unlock(&g_upcie_ipc_srv.lock);
	}

	return 0;
}

/*
 * Describe the heap in the heap, for a client to rebuild its translation from: one base per
 * granule for physical addresses, the header alone behind an IOMMU
 */
static int
_heap_desc_alloc(uint64_t *desc_offset)
{
	const struct dmamem *dmem = &g_upcie_rte.aspace.mem.dmem;
	const int uio = g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_UIO_LUT;
	struct hostmem_shared_desc *desc;
	size_t offset;
	int err;

	err = xnvme_be_upcie_heap_alloc(
		uio ? hostmem_shared_desc_nbytes(g_upcie_rte.aspace.mem.hp.nphys) : sizeof(*desc),
		0, &offset);
	if (err) {
		return err;
	}
	desc = (void *)((char *)dmem->base_va + offset);
	err = uio ? hostmem_shared_desc_fill(desc, &g_upcie_rte.aspace.mem.hp)
		  : hostmem_shared_desc_fill_arithmetic(desc, dmem->size, dmem->base_iova);
	if (err) {
		xnvme_be_upcie_heap_free(offset);
		return err;
	}
	*desc_offset = offset;

	return 0;
}

int
xnvme_be_upcie_ipc_serve_start(struct xnvme_dev **devs, int ndevs, uint32_t homi_id)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	char path[sizeof(srv->path)];
	uint64_t desc_offset = 0;
	int err;

	if (g_upcie_ipc_alive) {
		return -EBUSY;
	}
	if (!devs || (ndevs < 1) || (ndevs > XNVME_CPLANE_MAX_CTRLRS) ||
	    !g_upcie_rte.aspace_alive || !g_upcie_rte.mem.heap_alive) {
		return -EINVAL;
	}

	err = _heap_desc_alloc(&desc_offset);
	if (err) {
		XNVME_DEBUG("FAILED: describing the heap; err(%d)", err);
		return err;
	}
	err = _srv_init(desc_offset);
	if (err) {
		xnvme_be_upcie_heap_free(desc_offset);
		return err;
	}
	g_upcie_ipc_desc_offset = desc_offset;
	g_upcie_ipc_desc_alive = 1;
	g_upcie_ipc_threadless = 0;
	g_upcie_ipc_alive = 1;

	for (int i = 0; i < ndevs; ++i) {
		struct xnvme_be_upcie_state *state = &xnvme_be_state(devs[i])->upcie_state;

		err = xnvme_be_upcie_ipc_serve_ctrlr_add(state->ctrlr->ctrl, devs[i]->ident.uri);
		if (err != i) {
			xnvme_be_upcie_ipc_serve_stop();
			return (err < 0) ? err : -EIO;
		}
		if (state->ctrlr->sync.qid) {
			g_upcie_ipc_ctrlrs[i].sync = &state->ctrlr->sync;
			g_upcie_ipc_ctrlrs[i].sync_sq_offset = state->ctrlr->sync_offsets.sq;
			g_upcie_ipc_ctrlrs[i].sync_cq_offset = state->ctrlr->sync_offsets.cq;
		}
	}

	xnvme_be_upcie_ipc_serve_path(homi_id, path, sizeof(path));
	err = upcie_server_listen(srv, path);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_listen(%s); err(%d)", path, err);
		xnvme_be_upcie_ipc_serve_stop();
		return err;
	}

	return 0;
}

int
xnvme_be_upcie_ipc_serve_local_start(void)
{
	uint64_t desc_offset = 0;
	int err;

	if (g_upcie_ipc_alive) {
		return -EBUSY;
	}
	if (!g_upcie_rte.aspace_alive || !g_upcie_rte.mem.heap_alive) {
		return -EINVAL;
	}

	err = _heap_desc_alloc(&desc_offset);
	if (err) {
		XNVME_DEBUG("FAILED: describing the heap; err(%d)", err);
		return err;
	}
	err = _srv_init(desc_offset);
	if (err) {
		xnvme_be_upcie_heap_free(desc_offset);
		return err;
	}
	g_upcie_ipc_desc_offset = desc_offset;
	g_upcie_ipc_desc_alive = 1;
	g_upcie_ipc_threadless = 1;
	g_upcie_ipc_alive = 1;

	return 0;
}

int
xnvme_be_upcie_ipc_serve_connect_local(struct upcie_ipc_conn *conn)
{
	if (!g_upcie_ipc_alive || !g_upcie_ipc_threadless) {
		return -ENOTCONN;
	}

	return upcie_server_connect_local(&g_upcie_ipc_srv, conn, 0);
}

void
xnvme_be_upcie_ipc_serve_disconnect_local(struct upcie_ipc_conn *conn)
{
	if (g_upcie_ipc_alive && g_upcie_ipc_threadless) {
		upcie_server_disconnect_local(&g_upcie_ipc_srv, conn);
	}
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
xnvme_be_upcie_ipc_serve_idle(uint32_t dev_index)
{
	struct ipc_ctrlr *c;
	int fatal;

	if (!g_upcie_ipc_alive || g_upcie_ipc_threadless || (dev_index >= g_upcie_ipc_nctrlrs) ||
	    !g_upcie_ipc_ctrlrs[dev_index].ctrl) {
		return;
	}
	c = &g_upcie_ipc_ctrlrs[dev_index];

	_aq_lock();
	fatal = _csts_fatal(c);
	if (c->aer.inflight) {
		_aq_poll(c);
	}
	_aq_unlock();
	if (fatal) {
		upcie_server_dev_fail(&g_upcie_ipc_srv, dev_index);
	}
	_aer_handle(c, dev_index);
}

void
xnvme_be_upcie_ipc_serve_poll(void)
{
	int locked;

	if (!g_upcie_ipc_alive || !g_upcie_ipc_threadless) {
		return;
	}

	/* The base's lock serialises the admin queues without controller threads */
	locked = pthread_mutex_lock(&g_upcie_ipc_srv.lock);
	if (locked && (locked != EDEADLK)) {
		return;
	}
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		struct ipc_ctrlr *c = &g_upcie_ipc_ctrlrs[i];

		if (c->ctrl && _csts_fatal(c)) {
			upcie_server_dev_fail(&g_upcie_ipc_srv, i);
		}
		if (c->ctrl && c->aer.inflight) {
			_aq_poll(c);
		}
		if (c->ctrl) {
			_aer_handle(c, i);
		}
	}
	if (!locked) {
		pthread_mutex_unlock(&g_upcie_ipc_srv.lock);
	}
}

void
xnvme_be_upcie_ipc_serve_stop(void)
{
	pthread_mutex_lock(&g_upcie_ipc_lock);
	if (!g_upcie_ipc_alive) {
		pthread_mutex_unlock(&g_upcie_ipc_lock);
		return;
	}
	/* A removal calls into the base, which upcie_server_term() ends */
	g_upcie_ipc_stopping = 1;
	while (g_upcie_ipc_gone_running) {
		pthread_cond_wait(&g_upcie_ipc_gone_cond, &g_upcie_ipc_lock);
	}
	pthread_mutex_unlock(&g_upcie_ipc_lock);

	/* Waits for the releases owed to the controllers' threads, which still run */
	upcie_server_term(&g_upcie_ipc_srv);
	for (uint32_t i = 0; i < g_upcie_ipc_nctrlrs; ++i) {
		if (g_upcie_ipc_ctrlrs[i].busy) {
			_aq_lock();
			upcie_aspace_device_close(&g_upcie_rte.aspace,
						  &g_upcie_ipc_ctrlrs[i].ctrl->dev);
			_aq_unlock();
		}
	}
	_ctrlrs_free();
	if (g_upcie_ipc_desc_alive) {
		xnvme_be_upcie_heap_free(g_upcie_ipc_desc_offset);
		g_upcie_ipc_desc_alive = 0;
	}
	g_upcie_ipc_threadless = 0;
	pthread_mutex_lock(&g_upcie_ipc_lock);
	g_upcie_ipc_alive = 0;
	g_upcie_ipc_stopping = 0;
	pthread_mutex_unlock(&g_upcie_ipc_lock);
}

#endif /* XNVME_BE_UPCIE_ENABLED */
