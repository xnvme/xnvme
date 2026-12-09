// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_cmd.h>
#include <xnvme_dev.h>
#include <xnvme_lock.h>
#include <xnvme_queue.h>

int
xnvme_queue_term(struct xnvme_queue *queue)
{
	int err;

	if (!queue) {
		XNVME_DEBUG("FAILED: !queue");
		return -EINVAL;
	}

	xnvme_lock();
	err = queue->base.dev ? queue->base.dev->be.async.term(queue) : 0;
	xnvme_unlock();
	if (err) {
		XNVME_DEBUG("FAILED: backend queue-termination failed with err: %d", err);
	}

	free(queue);

	return err;
}

static void
callback_noop(struct xnvme_cmd_ctx *XNVME_UNUSED(ctx), void *XNVME_UNUSED(cb_arg))
{
	return;
}

int
xnvme_queue_alloc(struct xnvme_dev *dev, uint16_t capacity, int opts, struct xnvme_queue **queue)
{
	size_t queue_nbytes;

	if (!dev) {
		XNVME_DEBUG("FAILED: !dev");
		return -EINVAL;
	}
	if (!(xnvme_is_pow2(capacity) && (capacity < 4096))) {
		XNVME_DEBUG("EINVAL: capacity: %u", capacity);
		return -EINVAL;
	}

	queue_nbytes = sizeof(**queue) + (capacity + 1) * sizeof(*((*queue)->pool_storage));

	*queue = calloc(1, queue_nbytes);
	if (!*queue) {
		XNVME_DEBUG("FAILED: calloc(queue), err: %s", strerror(errno));
		return -errno;
	}
	(*queue)->base.capacity = capacity;
	(*queue)->base.dev = dev;
	(*queue)->base.opts = opts;

	SLIST_INIT(&(*queue)->base.pool);

	for (uint32_t i = 0; i <= (*queue)->base.capacity; ++i) {
		(*queue)->pool_storage[i].dev = dev;
		(*queue)->pool_storage[i].async.queue = *queue;
		(*queue)->pool_storage[i].async.cb = callback_noop;
		(*queue)->pool_storage[i].async.cb_arg = NULL;
		(*queue)->pool_storage[i].opts = XNVME_CMD_ASYNC;
		(*queue)->pool_storage[i].id = i;

		SLIST_INSERT_HEAD(&(*queue)->base.pool, &((*queue)->pool_storage[i]), link);
	}

	return 0;
}

int
xnvme_queue_init(struct xnvme_dev *dev, uint16_t capacity, int opts, struct xnvme_queue **queue)
{
	int err;

	if (opts & XNVME_QUEUE_EXTERNAL) {
		XNVME_DEBUG("FAILED: opts(0x%x) holds a flag of xNVMe's own", opts);
		return -EINVAL;
	}
	err = xnvme_queue_alloc(dev, capacity, opts, queue);
	if (err) {
		return err;
	}

	xnvme_lock();
	err = dev->be.async.init(*queue, opts);
	xnvme_unlock();
	if (err) {
		XNVME_DEBUG("FAILED: backend-queue initialization with err: %d", err);
		free(*queue);
		*queue = NULL;
		return err;
	}

	return 0;
}

int
xnvme_queue_create(struct xnvme_dev *dev, const struct xnvme_queue_opts *opts,
		   struct xnvme_queue **queue)
{
	int flags, err;

	if (!dev || !opts || !queue) {
		XNVME_DEBUG("FAILED: !dev || !opts || !queue");
		return -EINVAL;
	}
	if (opts->capacity > UINT16_MAX) {
		XNVME_DEBUG("FAILED: capacity(%u)", opts->capacity);
		return -EINVAL;
	}
	flags = (opts->reap ? XNVME_QUEUE_REAP : 0) | (opts->iopoll ? XNVME_QUEUE_IOPOLL : 0) |
		(opts->sqpoll ? XNVME_QUEUE_SQPOLL : 0);

	if (!opts->sq && !opts->cq && !opts->cq_mirror) {
		return xnvme_queue_init(dev, (uint16_t)opts->capacity, flags, queue);
	}
	if (opts->cq_mirror && !opts->cq) {
		XNVME_DEBUG("FAILED: cq_mirror without cq");
		return -EINVAL;
	}
	if (opts->external && (!opts->sq || !opts->cq || opts->cq_mirror)) {
		XNVME_DEBUG("FAILED: external without sq and cq, or with cq_mirror");
		return -EINVAL;
	}
	flags |= opts->external ? XNVME_QUEUE_EXTERNAL : 0;
	if (!dev->be.async.init_placed) {
		XNVME_DEBUG("FAILED: be(%s) cannot place a queue", dev->be.attr.name);
		return -ENOTSUP;
	}

	err = xnvme_queue_alloc(dev, (uint16_t)opts->capacity, flags, queue);
	if (err) {
		return err;
	}

	xnvme_lock();
	err = dev->be.async.init_placed(*queue, opts);
	xnvme_unlock();
	if (err) {
		XNVME_DEBUG("FAILED: placing the queue; err(%d)", err);
		free(*queue);
		*queue = NULL;
	}

	return err;
}

int
xnvme_queue_delete(struct xnvme_queue *queue)
{
	return xnvme_queue_term(queue);
}

static const struct {
	const char *id;
	enum xnvme_queue_iface iface;
} g_ifaces[] = {
	{"upcie", XNVME_QUEUE_IFACE_NVME_PCIE},
	{"emu", XNVME_QUEUE_IFACE_EMU},
	{"thrpool", XNVME_QUEUE_IFACE_THRPOOL},
	{"posix", XNVME_QUEUE_IFACE_POSIX},
	{"libaio", XNVME_QUEUE_IFACE_LIBAIO},
	{"io_uring", XNVME_QUEUE_IFACE_IO_URING},
	{"io_uring_cmd", XNVME_QUEUE_IFACE_IO_URING_CMD},
	{"io_uring_dmabuf", XNVME_QUEUE_IFACE_IO_URING_DMABUF},
	{"spdk", XNVME_QUEUE_IFACE_SPDK},
	{"libvfn", XNVME_QUEUE_IFACE_LIBVFN},
	{"rdma", XNVME_QUEUE_IFACE_RDMA},
	{"iocp", XNVME_QUEUE_IFACE_IOCP},
	{"iocp_th", XNVME_QUEUE_IFACE_IOCP_TH},
	{"io_ring", XNVME_QUEUE_IFACE_IO_RING},
	{"kqueue", XNVME_QUEUE_IFACE_KQUEUE},
	{"nil", XNVME_QUEUE_IFACE_NIL},
};

int
xnvme_queue_get_info(struct xnvme_queue *queue, struct xnvme_queue_info *info)
{
	int opts;

	if (!queue || !info) {
		return -EINVAL;
	}
	opts = queue->base.opts;

	memset(info, 0, sizeof(*info));
	info->iface = XNVME_QUEUE_IFACE_OTHER;
	for (size_t i = 0; i < sizeof(g_ifaces) / sizeof(*g_ifaces); ++i) {
		if (!strcmp(queue->base.dev->be.async.id, g_ifaces[i].id)) {
			info->iface = g_ifaces[i].iface;
			break;
		}
	}
	info->capacity = queue->base.capacity;
	info->reap = !!(opts & XNVME_QUEUE_REAP);
	info->iopoll = !!(opts & XNVME_QUEUE_IOPOLL);
	info->sqpoll = !!(opts & XNVME_QUEUE_SQPOLL);
	info->external = !!(opts & XNVME_QUEUE_EXTERNAL);
	info->sq.dmabuf_fd = -1;
	info->cq.dmabuf_fd = -1;
	info->doorbells.dmabuf_fd = -1;

	return queue->base.dev->be.async.get_info ? queue->base.dev->be.async.get_info(queue, info)
						  : 0;
}

int
xnvme_queue_set_cb(struct xnvme_queue *queue, xnvme_queue_cb cb, void *cb_arg)
{
	if (queue->base.opts & XNVME_QUEUE_REAP) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i <= queue->base.capacity; ++i) {
		queue->pool_storage[i].async.cb = cb;
		queue->pool_storage[i].async.cb_arg = cb_arg;
	}

	return 0;
}

int
xnvme_queue_poke(struct xnvme_queue *queue, uint32_t max)
{
	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return -EPERM;
	}
	if (queue->base.opts & XNVME_QUEUE_REAP) {
		return -EINVAL;
	}
	if (!queue->base.outstanding) {
		return 0;
	}

	return queue->base.dev->be.async.poke(queue, max);
}

int
xnvme_queue_drain(struct xnvme_queue *queue)
{
	int acc = 0;

	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return -EPERM;
	}
	if (queue->base.opts & XNVME_QUEUE_REAP) {
		return -EINVAL;
	}
	while (queue->base.outstanding) {
		int err;

		err = xnvme_queue_poke(queue, 0);
		if (err < 0) {
			XNVME_DEBUG("FAILED: xnvme_queue_poke(), err: %d", err);
			return err;
		}

		acc += err;
	}

	return acc;
}

int
xnvme_queue_reap(struct xnvme_queue *queue, struct xnvme_cmd_ctx **completions, uint32_t max,
		 uint32_t *ncompleted)
{
	*ncompleted = 0;

	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return -EPERM;
	}
	if (!(queue->base.opts & XNVME_QUEUE_REAP)) {
		return -EINVAL;
	}
	if (!max) {
		return -EINVAL;
	}
	if (!queue->base.outstanding) {
		return 0;
	}

	return queue->base.dev->be.async.reap(queue, completions, max, ncompleted);
}

uint32_t
xnvme_queue_get_capacity(struct xnvme_queue *queue)
{
	return queue->base.capacity;
}

uint32_t
xnvme_queue_get_outstanding(struct xnvme_queue *queue)
{
	return queue->base.outstanding;
}

struct xnvme_cmd_ctx *
xnvme_queue_get_cmd_ctx(struct xnvme_queue *queue)
{
	struct xnvme_cmd_ctx *ctx = (struct xnvme_cmd_ctx *)SLIST_FIRST(&queue->base.pool);

	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		errno = EPERM;
		return NULL;
	}
	if (!ctx) {
		errno = ENOMEM;
		return ctx;
	}

	SLIST_REMOVE_HEAD(&queue->base.pool, link);

	return ctx;
}

int
xnvme_queue_put_cmd_ctx(struct xnvme_queue *queue, struct xnvme_cmd_ctx *ctx)
{
	SLIST_INSERT_HEAD(&queue->base.pool, (struct xnvme_cmd_ctx_entry *)ctx, link);

	return 0;
}

int
xnvme_queue_get_completion_fd(struct xnvme_queue *queue)
{
	return queue->base.dev->be.async.get_completion_fd(queue);
}
