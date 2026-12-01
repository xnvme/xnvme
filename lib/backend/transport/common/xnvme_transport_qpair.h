// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_TRANSPORT_QPAIR_H
#define __INTERNAL_XNVME_TRANSPORT_QPAIR_H

#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>

#include <xnvme_transport_base.h>
#include <xnvme_transport_mem.h>
#include <xnvme_transport_debug.h>
#include <xnvme_transport_ctrlr.h>

struct xnvme_transport_qpair;
struct xnvme_transport_qpair_ops;
struct xnvme_transport_ns;
struct xnvme_spec_cpl;

#define XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair)                      \
	do {                                                              \
		if (qpair) {                                              \
			qpair->state = XNVME_TRANSPORT_QPAIR_STATE_ERROR; \
			xnvme_transport_qpair_flush_all_active(qpair);    \
		}                                                         \
	} while (0)

static inline void
xnvme_transport_qpair_flush_all_active(struct xnvme_transport_qpair *qpair);

struct xnvme_transport_req {
	SLIST_ENTRY(xnvme_transport_req) next;
	void *context;
	uint16_t cid;
	uint8_t complete;
	uint8_t active;
	int status; ///< 0 on success, otherwise -errno
	uint8_t padding[8];
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_transport_req) == 32,
		    "Unexpected size for xnvme_transport_req");

struct xnvme_transport_req_pool {
	uint64_t entries;
	uint64_t allocated;
	SLIST_HEAD(, xnvme_transport_req) free_list;
	struct xnvme_transport_req reqs[];
};

static inline int
xnvme_transport_req_pool_alloc(struct xnvme_transport_req_pool **pool, uint64_t entries)
{
	struct xnvme_transport_req_pool *p;
	uint64_t pool_size = sizeof(struct xnvme_transport_req_pool) +
			     entries * sizeof(struct xnvme_transport_req);

	p = calloc(1, pool_size);
	if (!p) {
		return -ENOMEM;
	}

	p->entries = entries;

	SLIST_INIT(&p->free_list);
	for (uint64_t i = 0; i < entries; i++) {
		p->reqs[i].cid     = i;
		p->reqs[i].context = NULL;
		SLIST_INSERT_HEAD(&p->free_list, &p->reqs[i], next);
	}

	*pool = p;
	return 0;
}

static inline void
xnvme_transport_req_pool_free(struct xnvme_transport_req_pool *pool)
{
	free(pool);
}

static inline struct xnvme_transport_req *
xnvme_transport_req_get(struct xnvme_transport_req_pool *pool, uint64_t index)
{
	if (index >= pool->entries) {
		return NULL;
	}

	if (!pool->reqs[index].active) {
		return NULL;
	}

	return &pool->reqs[index];
}

static inline struct xnvme_transport_req *
xnvme_transport_req_alloc(struct xnvme_transport_req_pool *pool, void *context)
{
	struct xnvme_transport_req *req = SLIST_FIRST(&pool->free_list);

	if (req) {
		SLIST_REMOVE_HEAD(&pool->free_list, next);
		req->context  = context;
		req->active   = 1;
		req->complete = 0;
		req->status   = 0;
		pool->allocated++;
	}

	return req;
}

static inline void
xnvme_transport_req_free(struct xnvme_transport_req_pool *pool, struct xnvme_transport_req *req)
{
	req->active = 0;
	SLIST_INSERT_HEAD(&pool->free_list, req, next);
	pool->allocated--;
}

static inline bool
xnvme_transport_req_is_complete(struct xnvme_transport_req *req)
{
	return req->complete;
}

static inline bool
xnvme_transport_req_has_error(struct xnvme_transport_req *req)
{
	return req->status != 0;
}

/**
 * Circular queue of completed command contexts, held for xnvme_queue_reap()
 *
 * It has one slot per request of the qpair. A context in the ring is not available for
 * submission, so the contexts in the ring and the requests in flight together never exceed
 * `entries`, and a push always has room.
 */
struct xnvme_transport_cpl_ring {
	uint32_t entries; ///< Number of slots
	uint32_t head;    ///< Slot of the oldest context
	uint32_t count;   ///< Number of contexts held
	struct xnvme_cmd_ctx *ctxs[];
};

static inline int
xnvme_transport_cpl_ring_alloc(struct xnvme_transport_cpl_ring **ring, uint32_t entries)
{
	struct xnvme_transport_cpl_ring *r;

	r = calloc(1, sizeof(*r) + entries * sizeof(*r->ctxs));
	if (!r) {
		return -ENOMEM;
	}

	r->entries = entries;

	*ring = r;
	return 0;
}

static inline void
xnvme_transport_cpl_ring_free(struct xnvme_transport_cpl_ring *ring)
{
	free(ring);
}

static inline void
xnvme_transport_cpl_ring_push(struct xnvme_transport_cpl_ring *ring, struct xnvme_cmd_ctx *ctx)
{
	uint32_t tail = ring->head + ring->count;

	assert(ring->count < ring->entries);

	if (tail >= ring->entries) {
		tail -= ring->entries;
	}

	ring->ctxs[tail] = ctx;
	ring->count++;
}

/**
 * Moves up to @max contexts from @ring to @completions, oldest first. Returns how many it moved.
 */
static inline uint32_t
xnvme_transport_cpl_ring_pop(struct xnvme_transport_cpl_ring *ring,
			     struct xnvme_cmd_ctx **completions, uint32_t max)
{
	uint32_t n = ring->count < max ? ring->count : max;

	for (uint32_t i = 0; i < n; i++) {
		completions[i] = ring->ctxs[ring->head];
		if (++ring->head == ring->entries) {
			ring->head = 0;
		}
	}
	ring->count -= n;

	return n;
}

enum xnvme_transport_qpair_state {
	XNVME_TRANSPORT_QPAIR_STATE_INVALID = 0,
	XNVME_TRANSPORT_QPAIR_STATE_INIT,
	XNVME_TRANSPORT_QPAIR_STATE_CONNECTING,
	XNVME_TRANSPORT_QPAIR_STATE_CONNECTED, /* transport up; Fabric Connect sent, awaiting
						* response
						*/
	XNVME_TRANSPORT_QPAIR_STATE_READY, /* Fabric Connect Response received; queue ready for I/O
					    */
	XNVME_TRANSPORT_QPAIR_STATE_DISCONNECTED,
	XNVME_TRANSPORT_QPAIR_STATE_ERROR,
	XNVME_TRANSPORT_QPAIR_STATE_MAX = XNVME_TRANSPORT_QPAIR_STATE_ERROR,
};

struct xnvme_transport_qpair_attr {
	uint16_t qid;
	uint16_t qsize;
	uint16_t cntlid;
	uint32_t capsule_size;
	uint32_t completion_size;
};

struct xnvme_transport_qpair {
	const struct xnvme_transport_qpair_ops *ops;
	enum xnvme_transport_qpair_state state;
	struct xnvme_transport_qpair_attr attr;
	struct xnvme_transport_req_pool *req_pool;
	struct xnvme_transport_cpl_ring *cpl_ring; ///< Set on a reap queue, else NULL
	struct xnvme_transport_ctrlr *ctrlr;
	struct xnvme_dev *dev; ///< Pointer to the underlying xNVMe device
	pthread_mutex_t lock;
};

// Attributes of every admin qpair. The controller ID is assigned by the Fabrics Connect.
#define XNVME_TRANSPORT_ADMIN_QPAIR_ATTR                              \
	{                                                             \
		.qid             = XNVME_TRANSPORT_ADMIN_QUEUE_ID,    \
		.qsize           = 8,                                 \
		.capsule_size    = NVME_CMD_CAPSULE_SIZE,             \
		.completion_size = NVME_CPL_CAPSULE_SIZE,             \
		.cntlid          = TRANSPORT_ADMINQ_DYNAMIC_CTRLR_ID, \
	}

/**
 * Core ctrlr/qpair lifecycle and the hot-path submit/poll wrappers.
 *
 * connect / disconnect / destroy
 *   Manage the lifetime of the underlying transport connection. On connect the
 *   transport must pre-post receive buffers before returning. These are owned
 *   by the transport; the protocol layer never calls post_recv for them.
 *
 * qpair_submit
 *   Post one capsule (capsule, nbytes) onto the send queue, with @cid going
 *   into the transport work request identifier. The CID is already set in the
 *   capsule. The caller may reuse the buffer as soon as `qpair_submit`
 *   returns. The transport does not interpret the bytes.
 *
 * qpair_poll
 *   Drive the transport's completion machinery. For every received response
 *   capsule it calls `xnvme_transport_qpair_complete()`, the only up-call from
 *   the transport into the core. Returns the number of
 *   completions processed, or a negative errno on error.
 */

int
xnvme_transport_qpair_create(struct xnvme_transport_ctrlr *ctrlr, struct xnvme_dev *dev,
			     struct xnvme_transport_qpair_attr *attr,
			     struct xnvme_transport_qpair **qpair);

/**
 * Creates an I/O qpair on the controller association of @ns. The qid is taken from the namespace
 * and returned to it when the qpair is destroyed, so the qpair must be destroyed before @ns.
 * @qsize is bounded by CAP.MQES.
 */
int
xnvme_transport_qpair_create_io(struct xnvme_transport_ns *ns, struct xnvme_dev *dev,
				uint32_t qsize, struct xnvme_transport_qpair **qpair);

int
xnvme_transport_qpair_connect(struct xnvme_transport_qpair *qpair);
int
xnvme_transport_qpair_disconnect(struct xnvme_transport_qpair *qpair);

/**
 * Destroys @qpair, disconnecting it first when it is connected. A failed disconnect is logged and
 * does not prevent the destroy.
 */
int
xnvme_transport_qpair_destroy(struct xnvme_transport_qpair *qpair, struct xnvme_transport_ns *ns);

/**
 * Makes @qpair hold completed command contexts in its `cpl_ring` instead of calling their
 * callbacks, for a queue initialized with XNVME_QUEUE_REAP. Called once, before the first
 * submission. The ring is freed by xnvme_transport_qpair_destroy().
 */
int
xnvme_transport_qpair_enable_reap(struct xnvme_transport_qpair *qpair);

/**
 * The only up-call from the transport into the core.
 * Looks up the request by `cpl->cid` in `qpair->req_pool`, copies the
 * completion into the request's `xnvme_cmd_ctx.cpl`, and marks the request
 * done. Returns 0, or a negative errno for an unknown or inactive CID.
 */
int
xnvme_transport_qpair_complete(struct xnvme_transport_qpair *qpair,
			       const struct xnvme_spec_cpl *cpl);

/**
 * Posts the command in @ctx, the hot-path data-plane entry. The request CID
 * replaces the command CID and is also the transport work request identifier.
 * On success @req_out is the in-flight request.
 */
static inline int
xnvme_transport_qpair_submit(struct xnvme_transport_qpair *qpair, struct xnvme_cmd_ctx *ctx,
			     struct xnvme_transport_req **req_out)
{
	struct xnvme_transport_req *req;
	int err;

	req = xnvme_transport_req_alloc(qpair->req_pool, ctx);
	if (!req) {
		return -EBUSY;
	}

	ctx->cmd.common.cid = req->cid;

	err = qpair->ops->qpair_submit(qpair, &ctx->cmd, sizeof(ctx->cmd), req->cid);
	if (err) {
		_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD_IO,
				 "FAILED: qpair->ops->qpair_submit(), err: %d", err);
		xnvme_transport_req_free(qpair->req_pool, req);
		return err;
	}

	*req_out = req;

	return 0;
}

/**
 * Processes up to @max completions, the hot-path data-plane entry. Returns
 * the number of completions processed, or a negative errno.
 */
static inline int
xnvme_transport_qpair_poll(struct xnvme_transport_qpair *qpair, uint32_t max)
{
	return qpair->ops->qpair_poll(qpair, max);
}

static inline bool
xnvme_transport_qpair_has_error(struct xnvme_transport_qpair *qpair)
{
	return qpair->state == XNVME_TRANSPORT_QPAIR_STATE_ERROR;
}

static inline bool
xnvme_transport_qpair_is_connected(struct xnvme_transport_qpair *qpair)
{
	return qpair->state == XNVME_TRANSPORT_QPAIR_STATE_CONNECTED ||
	       qpair->state == XNVME_TRANSPORT_QPAIR_STATE_READY;
}

#define XNVME_TRANSPORT_SYNC_TIMEOUT_MSEC 30000ULL

/**
 * Polls @qpair until @req completes, fails, or @timeout_msec elapses.
 *
 * @return 0 when successful,
 * -ETIMEDOUT when @timeout_msec elapsed first.
 * -ECONNRESET when the qpair has encountered an error.
 * - Other negative errno values may indicate different errors.
 */
static inline int
xnvme_transport_wait_for_completion(struct xnvme_transport_qpair *qpair,
				    struct xnvme_transport_req *req, uint64_t timeout_msec)
{
	const uint64_t timeout_ns = timeout_msec * 1000000ULL;
	const uint64_t start      = _xnvme_timer_clock_sample();
	int ret;

	while (!xnvme_transport_req_is_complete(req)) {
		if (xnvme_transport_req_has_error(req)) {
			break;
		}

		if (xnvme_transport_qpair_has_error(qpair)) {
			req->status = -ECONNRESET;
			break;
		}

		ret = xnvme_transport_qpair_poll(qpair, 1);
		if (ret < 0) {
			// The request may have completed in this poll, or a handler may already
			// have recorded a more specific error on it
			if (!xnvme_transport_req_is_complete(req) &&
			    !xnvme_transport_req_has_error(req)) {
				req->status = ret;
			}
			break;
		}

		if (_xnvme_timer_clock_sample() - start >= timeout_ns) {
			_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD_IO,
					 "FAILED: request timed out after %lu msec", timeout_msec);
			req->status = -ETIMEDOUT;
			break;
		}
	}

	return req->status;
}

static inline int
xnvme_transport_qpair_submit_sync(struct xnvme_transport_qpair *qpair, struct xnvme_cmd_ctx *ctx)
{
	struct xnvme_transport_req *req;
	int err;

	err = xnvme_transport_qpair_submit(qpair, ctx, &req);
	if (err) {
		return err;
	}

	err = xnvme_transport_wait_for_completion(qpair, req, XNVME_TRANSPORT_SYNC_TIMEOUT_MSEC);
	switch (err) {
	case -ETIMEDOUT:
	case -ECONNRESET:
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
		break;
	default:
		break;
	}

	xnvme_transport_req_free(qpair->req_pool, req);

	return err;
}

/**
 * Points @ctx's command at @dbuf with a keyed SGL, using the key of the
 * registered buffer containing it. A NULL or empty @dbuf yields an empty data block descriptor.
 */
static inline int
xnvme_transport_cmd_set_sgl(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes)
{
	uint32_t key;
	int err;

	ctx->cmd.common.flags =
		xnvme_bits_set(ctx->cmd.common.flags, XNVME_SPEC_CMD_COMMON_FLAGS_PSDT,
			       XNVME_SPEC_PSDT_SGL_MPTR_CONTIGUOUS);

	// Commands without data carry a zeroed data block descriptor
	if (!dbuf || !dbuf_nbytes) {
		memset(&ctx->cmd.common.dptr.sgl, 0, sizeof(ctx->cmd.common.dptr.sgl));
		return 0;
	}

	if (dbuf_nbytes > TRANSPORT_KEYED_SGL_MAX_LEN) {
		_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD_IO,
				 "FAILED: transfer of %zu bytes exceeds the keyed SGL limit",
				 dbuf_nbytes);
		return -EINVAL;
	}

	err = xnvme_transport_registration_lookup_key(ctx->dev, dbuf, dbuf_nbytes, &key);
	if (err) {
		_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD_IO,
				 "FAILED: xnvme_transport_registration_lookup_key(), err: %d",
				 err);
		return err;
	}

	xnvme_transport_keyed_sgl_init(&ctx->cmd.common.dptr.sgl, dbuf, dbuf_nbytes, key);

	return 0;
}

/**
 * Synchronous command with an optional data buffer, shared by the admin and sync backends.
 */
static inline int
xnvme_transport_cmd_sync(struct xnvme_transport_qpair *qpair, struct xnvme_cmd_ctx *ctx,
			 void *dbuf, size_t dbuf_nbytes)
{
	int err;

	err = xnvme_transport_cmd_set_sgl(ctx, dbuf, dbuf_nbytes);
	if (err) {
		_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD,
				 "FAILED: xnvme_transport_cmd_set_sgl(), err: %d", err);
		return err;
	}

	err = xnvme_transport_qpair_submit_sync(qpair, ctx);
	if (err) {
		return err;
	}

	// An NVMe error status fails the command, as with the other backends
	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		_TRANSPORT_ERROR(TRANSPORT_DEBUG_CATEGORY_CMD,
				 "FAILED: command completed with sc: 0x%" PRIx64
				 ", sct: 0x%" PRIx64,
				 xnvme_bits_get(ctx->cpl.status, XNVME_SPEC_CQE_STATUS_SC),
				 xnvme_bits_get(ctx->cpl.status, XNVME_SPEC_CQE_STATUS_SCT));
		return -EIO;
	}

	return 0;
}

static inline void
xnvme_transport_handle_user_cb(struct xnvme_transport_qpair *qpair,
			       struct xnvme_transport_req *req, struct xnvme_cmd_ctx *ctx)
{
	// handle callback
	if (ctx->async.queue) {
		xnvme_transport_req_free(qpair->req_pool, req);

		// A reap queue holds the context for the next reap, which accounts for it in
		// 'outstanding' when it hands the context back
		if (qpair->cpl_ring) {
			xnvme_transport_cpl_ring_push(qpair->cpl_ring, ctx);
			return;
		}

		// do a user level completion
		ctx->async.queue->base.outstanding--;
		ctx->async.cb(ctx, ctx->async.cb_arg);
	}
}

static inline void
xnvme_transport_qpair_flush_all_active(struct xnvme_transport_qpair *qpair)
{
	struct xnvme_transport_req_pool *pool = qpair->req_pool;
	struct xnvme_transport_req *req       = &pool->reqs[0];
	struct xnvme_cmd_ctx *ctx;
	struct xnvme_spec_cpl *cpl;

	for (uint64_t i = 0; i < pool->entries; i++) {
		req = &pool->reqs[i];
		if (req->active) {
			ctx = req->context;
			cpl = &ctx->cpl;

			// write failed completion
			cpl->status = xnvme_bits_set(cpl->status, XNVME_SPEC_CQE_STATUS_SC,
						     XNVME_SPEC_PATH_SC_COMMAND_ABORTED);
			cpl->status = xnvme_bits_set(cpl->status, XNVME_SPEC_CQE_STATUS_SCT,
						     XNVME_STATUS_CODE_TYPE_PATH);
			cpl->status =
				xnvme_bits_set(cpl->status, XNVME_SPEC_CQE_STATUS_DNR, false);
			cpl->cid = req->cid;

			// write failed request
			req->status   = -ECANCELED;
			req->complete = 1;

			xnvme_transport_handle_user_cb(qpair, req, ctx);
		}
	}
}

#endif /* __INTERNAL_XNVME_TRANSPORT_QPAIR_H */