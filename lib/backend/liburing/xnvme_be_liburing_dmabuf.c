// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <xnvme_be.h>

#ifdef XNVME_BE_LIBURING_DMABUF_ENABLED
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xnvme_buf.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>
#include <xnvme_be_linux.h>
#include <xnvme_be_liburing.h>
#include <xnvme_be_liburing_dmabuf.h>
#include <xnvme_be_state.h>

// The kernel's io_uring dma-buf registration, from include/uapi/linux/io_uring.h
// of the series, which no liburing release has yet
#define XNVME_IORING_RSRC_UPDATE_EXTENDED (1U << 1)
#define XNVME_IO_REGBUF_TYPE_EMPTY 0
#define XNVME_IO_REGBUF_TYPE_DMABUF 2

struct xnvme_io_uring_regbuf_desc {
	uint32_t type;
	uint32_t flags;
	uint64_t size;
	uint64_t uaddr;
	int32_t dmabuf_fd;
	int32_t target_fd;
	uint64_t resv[6];
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_io_uring_regbuf_desc) == 80, "Incorrect size")

// A dma-buf registered with the rings of the device, at the 'sqe->buf_index' that
// is its index in the registry
struct xnvme_be_liburing_dmabuf_entry {
	void *vaddr;
	size_t nbytes;
	uint64_t offset; ///< Of 'vaddr' in the dma-buf
	int fd;          ///< -1 when the entry is free
	uint32_t refs;
};

struct xnvme_be_liburing_dmabuf {
	const struct xnvme_dev *dev;
	struct xnvme_be_liburing_dmabuf *next;
	struct xnvme_queue_liburing **queues; ///< Rings holding the entries in their buffer-table
	uint32_t nqueues;
	uint32_t nentries; ///< One past the highest entry ever used
	struct xnvme_be_liburing_dmabuf_entry entries[XNVME_BE_LIBURING_DMABUF_NENTRIES];
};

// Guards the registries; IO only reads the entries of its own
static pthread_mutex_t g_registries_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct xnvme_be_liburing_dmabuf *g_registries;
// Registered dma-bufs of all registries; written under the mutex, read without it on the sync path
static uint64_t g_nentries;

static void
_entry_release(struct xnvme_be_liburing_dmabuf_entry *entry)
{
	struct xnvme_buf_reg *reg = xnvme_buf_reg_any(entry);

	if (reg) {
		xnvme_buf_reg_remove(reg);
	}
	if (entry->fd >= 0) {
		close(entry->fd);
		__atomic_sub_fetch(&g_nentries, 1, __ATOMIC_RELAXED);
	}
	memset(entry, 0, sizeof(*entry));
	entry->fd = -1;
}

static int
_registry(const struct xnvme_dev *dev, bool create, struct xnvme_be_liburing_dmabuf **registry)
{
	struct xnvme_be_liburing_dmabuf *reg;

	for (reg = g_registries; reg; reg = reg->next) {
		if (reg->dev == dev) {
			*registry = reg;
			return 0;
		}
	}
	if (!create) {
		return -ENOENT;
	}

	reg = calloc(1, sizeof(*reg));
	if (!reg) {
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < XNVME_BE_LIBURING_DMABUF_NENTRIES; ++i) {
		reg->entries[i].fd = -1;
	}

	reg->dev = dev;
	reg->next = g_registries;
	g_registries = reg;

	*registry = reg;

	return 0;
}

static int
_registry_add(struct xnvme_be_liburing_dmabuf *registry, void *vaddr, size_t nbytes, int fd,
	      uint64_t offset)
{
	struct xnvme_be_liburing_dmabuf_entry *entry;
	uint32_t i;

	for (i = 0; i < XNVME_BE_LIBURING_DMABUF_NENTRIES; ++i) {
		if (registry->entries[i].fd < 0) {
			break;
		}
	}
	if (i == XNVME_BE_LIBURING_DMABUF_NENTRIES) {
		XNVME_DEBUG("FAILED: all %d dma-buf entries are in use",
			    XNVME_BE_LIBURING_DMABUF_NENTRIES);
		return -ENOMEM;
	}
	entry = &registry->entries[i];

	entry->vaddr = vaddr;
	entry->fd = fd;
	entry->nbytes = nbytes;
	entry->offset = offset;
	entry->refs = 1;
	if (i >= registry->nentries) {
		registry->nentries = i + 1;
	}
	__atomic_add_fetch(&g_nentries, 1, __ATOMIC_RELAXED);

	return i;
}

static int
_registry_lookup(struct xnvme_be_liburing_dmabuf *registry, const void *buf, size_t nbytes,
		 struct xnvme_be_liburing_dmabuf_entry **entry, uint64_t *offset)
{
	for (uint32_t i = 0; i < registry->nentries; ++i) {
		struct xnvme_be_liburing_dmabuf_entry *ent = &registry->entries[i];
		uint64_t off;

		if (ent->fd < 0) {
			continue;
		}
		if ((buf < ent->vaddr) || (buf >= (void *)((uint8_t *)ent->vaddr + ent->nbytes))) {
			continue;
		}

		off = (uint64_t)((const uint8_t *)buf - (const uint8_t *)ent->vaddr);
		if ((off + nbytes) > ent->nbytes) {
			XNVME_DEBUG("FAILED: buf(%p, %zu) overruns its dma-buf", buf, nbytes);
			return -EINVAL;
		}

		*entry = ent;
		*offset = ent->offset + off;

		return 0;
	}

	return -ENOENT;
}

static bool
_registry_overlaps(struct xnvme_be_liburing_dmabuf *registry, const void *vaddr, size_t nbytes)
{
	const uint8_t *lo = vaddr, *hi = lo + nbytes;

	for (uint32_t i = 0; i < registry->nentries; ++i) {
		const struct xnvme_be_liburing_dmabuf_entry *ent = &registry->entries[i];
		const uint8_t *ent_lo = ent->vaddr, *ent_hi = ent_lo + ent->nbytes;

		if ((ent->fd >= 0) && (lo < ent_hi) && (hi > ent_lo)) {
			return true;
		}
	}

	return false;
}

int
xnvme_be_liburing_dmabuf_untranslated(struct xnvme_be_liburing_dmabuf *registry, const void *buf,
				      size_t nbytes)
{
	if (registry && buf && nbytes && _registry_overlaps(registry, buf, nbytes)) {
		XNVME_DEBUG("FAILED: buf(%p, %zu) overlaps a registered dma-buf", buf, nbytes);
		return -EINVAL;
	}

	return 0;
}

int
xnvme_be_liburing_dmabuf_untranslated_dev(const struct xnvme_dev *dev, const void *buf,
					  size_t nbytes)
{
	struct xnvme_be_liburing_dmabuf *registry;
	int err;

	// Registering is not serialised with I/O, so a command racing a registration may miss it
	if (!__atomic_load_n(&g_nentries, __ATOMIC_RELAXED)) {
		return 0;
	}

	pthread_mutex_lock(&g_registries_mutex);
	err = _registry(dev, false, &registry);
	err = err ? 0 : xnvme_be_liburing_dmabuf_untranslated(registry, buf, nbytes);
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

void
xnvme_be_liburing_dmabuf_term(const struct xnvme_dev *dev)
{
	struct xnvme_be_liburing_dmabuf **link, *registry;

	pthread_mutex_lock(&g_registries_mutex);

	for (link = &g_registries; *link; link = &(*link)->next) {
		if ((*link)->dev == dev) {
			break;
		}
	}
	registry = *link;
	if (registry) {
		*link = registry->next;
	}

	pthread_mutex_unlock(&g_registries_mutex);

	if (!registry) {
		return;
	}

	for (uint32_t i = 0; i < registry->nentries; ++i) {
		if (registry->entries[i].fd >= 0) {
			_entry_release(&registry->entries[i]);
		}
	}
	for (struct xnvme_buf_reg *reg = xnvme_buf_reg_any(registry); reg;
	     reg = xnvme_buf_reg_any(registry)) {
		xnvme_buf_reg_remove(reg);
	}
	// A queue terminated after its device closes then finds nothing to detach
	for (uint32_t i = 0; i < registry->nqueues; ++i) {
		registry->queues[i]->dmabuf = NULL;
	}
	free(registry->queues);
	free(registry);
}

// Set slot 'index' of the buffer-table of 'ring_fd' to the dma-buf 'fd', for IO
// on 'target_fd', or empty it when 'fd' is negative
static int
_ring_fd_update(int ring_fd, uint32_t index, int fd, int target_fd)
{
	struct xnvme_io_uring_regbuf_desc desc = {0};
	struct io_uring_rsrc_update2 up = {0};
	int err;

	desc.type = (fd < 0) ? XNVME_IO_REGBUF_TYPE_EMPTY : XNVME_IO_REGBUF_TYPE_DMABUF;
	desc.dmabuf_fd = (fd < 0) ? 0 : fd;
	desc.target_fd = (fd < 0) ? 0 : target_fd;

	up.offset = index;
	up.nr = 1;
	up.data = (unsigned long)&desc;
	// NOTE: the kernel names this member 'flags'; liburing does not yet
	up.resv = XNVME_IORING_RSRC_UPDATE_EXTENDED;

	err = io_uring_register(ring_fd, IORING_REGISTER_BUFFERS_UPDATE, &up, sizeof(up));
	if (err != 1) {
		XNVME_DEBUG("FAILED: io_uring_register(BUFFERS_UPDATE), err: %d", err);
		return (err < 0) ? err : -EIO;
	}

	return 0;
}

static int
_ring_update(struct xnvme_queue_liburing *queue, uint32_t index, int fd)
{
	struct xnvme_be_linux_state *state = &xnvme_be_state(queue->base.dev)->linux_state;

	return _ring_fd_update(queue->ring.ring_fd, index, fd, state->posix.fd);
}

int
xnvme_be_liburing_dmabuf_supported(void)
{
	struct io_uring ring;
	int err;

	err = io_uring_queue_init(1, &ring, 0);
	if (err) {
		XNVME_DEBUG("FAILED: io_uring_queue_init(), err: %d", err);
		return err;
	}

	err = io_uring_register_buffers_sparse(&ring, 1);
	if (err) {
		XNVME_DEBUG("FAILED: io_uring_register_buffers_sparse(), err: %d", err);
		goto exit;
	}

	// A kernel without the series rejects the extended form with -EINVAL
	err = _ring_fd_update(ring.ring_fd, 0, -1, -1);
	if (err) {
		XNVME_DEBUG("INFO: the kernel cannot register dma-bufs with io_uring");
		err = -ENOTSUP;
	}

exit:
	io_uring_queue_exit(&ring);

	return err;
}

// Whether the descriptors 'a' and 'b' are of the same file, that is, the same dma-buf
static bool
_same_file(int a, int b)
{
	struct stat sa, sb;

	return !fstat(a, &sa) && !fstat(b, &sb) && (sa.st_dev == sb.st_dev) &&
	       (sa.st_ino == sb.st_ino);
}

int
xnvme_be_liburing_dmabuf_ref(const struct xnvme_dev *dev, const void *vaddr, size_t nbytes,
			     bool within, int fd)
{
	struct xnvme_be_liburing_dmabuf_entry *entry;
	struct xnvme_be_liburing_dmabuf *registry;
	uint64_t offset;
	int err;

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(dev, false, &registry);
	if (err) {
		goto exit;
	}
	err = _registry_lookup(registry, vaddr, nbytes, &entry, &offset);
	if ((err == -EINVAL) ||
	    ((err == -ENOENT) && _registry_overlaps(registry, vaddr, nbytes))) {
		// The range runs past the registration it starts in, or starts below one and runs
		// into it
		err = -EBUSY;
	}
	if (err) {
		goto exit;
	}
	if (offset && !within) {
		XNVME_DEBUG("FAILED: vaddr(%p) lies inside a registered dma-buf", vaddr);
		err = -EBUSY;
		goto exit;
	}
	if ((fd >= 0) && ((entry->nbytes != nbytes) || !_same_file(entry->fd, fd))) {
		XNVME_DEBUG("FAILED: another dma-buf is registered at vaddr(%p)", vaddr);
		err = -EBUSY;
		goto exit;
	}

	entry->refs += 1;

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

int
xnvme_be_liburing_dmabuf_add(const struct xnvme_dev *dev, void *vaddr, size_t nbytes, int fd,
			     uint64_t dmabuf_offset, enum xnvme_buf_xfer xfer)
{
	struct xnvme_be_liburing_dmabuf_entry *entry;
	struct xnvme_be_liburing_dmabuf *registry;
	struct xnvme_buf_reg *host;
	uint64_t offset;
	int index, err;

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(dev, true, &registry);
	if (err) {
		XNVME_DEBUG("FAILED: _registry(), err: %d", err);
		goto exit;
	}

	// Another thread may have added the allocation since the caller looked
	err = _registry_lookup(registry, vaddr, nbytes, &entry, &offset);
	if (!err) {
		entry->refs += 1;
		err = -EEXIST;
		goto exit;
	}
	if (err != -ENOENT) {
		err = (err == -EINVAL) ? -EBUSY : err;
		goto exit;
	}
	if (_registry_overlaps(registry, vaddr, nbytes)) {
		XNVME_DEBUG("FAILED: vaddr(%p, %zu) overlaps a registered dma-buf", vaddr, nbytes);
		err = -EBUSY;
		goto exit;
	}
	if (xnvme_buf_reg_find(registry, vaddr, nbytes, &host) != -ENOENT) {
		XNVME_DEBUG("FAILED: vaddr(%p, %zu) overlaps registered host memory", vaddr,
			    nbytes);
		err = -EBUSY;
		goto exit;
	}

	index = _registry_add(registry, vaddr, nbytes, fd, dmabuf_offset);
	if (index < 0) {
		XNVME_DEBUG("FAILED: _registry_add(), err: %d", index);
		err = index;
		goto exit;
	}
	if (xfer != XNVME_BUF_XFER_CPU) {
		err = xnvme_buf_reg_add_xfer(&registry->entries[index], vaddr, nbytes, 0, xfer);
		if (err) {
			registry->entries[index].fd = -1;
			_entry_release(&registry->entries[index]);
			goto exit;
		}
	}

	err = 0;
	for (uint32_t i = 0; i < registry->nqueues; ++i) {
		err = _ring_update(registry->queues[i], index, fd);
		if (err) {
			XNVME_DEBUG("FAILED: _ring_update(), err: %d", err);
			while (i--) {
				_ring_update(registry->queues[i], index, -1);
			}
			// The caller still owns and closes 'fd' when this fails
			registry->entries[index].fd = -1;
			__atomic_sub_fetch(&g_nentries, 1, __ATOMIC_RELAXED);
			_entry_release(&registry->entries[index]);
			goto exit;
		}
	}

	XNVME_DEBUG("INFO: registered dma-buf(%p, %zu) at index: %d", vaddr, nbytes, index);

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

int
xnvme_be_liburing_dmabuf_unref(const struct xnvme_dev *dev, const void *vaddr)
{
	struct xnvme_be_liburing_dmabuf_entry *entry;
	struct xnvme_be_liburing_dmabuf *registry;
	uint64_t offset;
	int err;

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(dev, false, &registry);
	if (err) {
		goto exit;
	}
	err = _registry_lookup(registry, vaddr, 1, &entry, &offset);
	if (err) {
		goto exit;
	}

	entry->refs -= 1;
	if (entry->refs) {
		goto exit;
	}

	for (uint32_t i = 0; i < registry->nqueues; ++i) {
		_ring_update(registry->queues[i], (uint32_t)(entry - registry->entries), -1);
	}
	_entry_release(entry);

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

// Host memory is recorded with the registry as owner; a command passes it to the kernel as an
// address, so a dma-buf registered over it would leave its payload untranslated
int
xnvme_be_liburing_dmabuf_host_ref(const struct xnvme_dev *dev, void *vaddr, size_t nbytes)
{
	struct xnvme_be_liburing_dmabuf *registry;
	struct xnvme_buf_reg *reg;
	int err;

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(dev, true, &registry);
	if (err) {
		XNVME_DEBUG("FAILED: _registry(), err: %d", err);
		goto exit;
	}
	if (_registry_overlaps(registry, vaddr, nbytes)) {
		XNVME_DEBUG("FAILED: vaddr(%p, %zu) overlaps a registered dma-buf", vaddr, nbytes);
		err = -EBUSY;
		goto exit;
	}

	err = xnvme_buf_reg_find(registry, vaddr, nbytes, &reg);
	if (!err) {
		reg->refs += 1;
	} else if (err == -ENOENT) {
		err = xnvme_buf_reg_add(registry, vaddr, nbytes, 0);
	}

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

int
xnvme_be_liburing_dmabuf_host_unref(const struct xnvme_dev *dev, const void *vaddr)
{
	struct xnvme_be_liburing_dmabuf *registry;
	struct xnvme_buf_reg *reg;
	int err;

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(dev, false, &registry);
	err = err ? err : xnvme_buf_reg_find(registry, vaddr, 1, &reg);
	if (err) {
		goto exit;
	}

	reg->refs -= 1;
	if (!reg->refs) {
		xnvme_buf_reg_remove(reg);
	}

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

int
xnvme_be_liburing_dmabuf_lookup(struct xnvme_be_liburing_dmabuf *registry, const void *buf,
				size_t nbytes, uint16_t *index, uint64_t *offset)
{
	struct xnvme_be_liburing_dmabuf_entry *entry;
	int err;

	err = _registry_lookup(registry, buf, nbytes, &entry, offset);
	if (err) {
		return err;
	}

	*index = (uint16_t)(entry - registry->entries);

	return 0;
}

int
xnvme_be_liburing_dmabuf_attach(struct xnvme_queue_liburing *queue)
{
	struct xnvme_be_liburing_dmabuf *registry;
	struct xnvme_queue_liburing **queues;
	int err;

	err = io_uring_register_buffers_sparse(&queue->ring, XNVME_BE_LIBURING_DMABUF_NENTRIES);
	if (err) {
		XNVME_DEBUG("FAILED: io_uring_register_buffers_sparse(), err: %d", err);
		return err;
	}

	pthread_mutex_lock(&g_registries_mutex);

	err = _registry(queue->base.dev, true, &registry);
	if (err) {
		XNVME_DEBUG("FAILED: _registry(), err: %d", err);
		goto exit;
	}

	// Load the dma-bufs mapped before the queue existed
	for (uint32_t i = 0; i < registry->nentries; ++i) {
		if (registry->entries[i].fd < 0) {
			continue;
		}
		err = _ring_update(queue, i, registry->entries[i].fd);
		if (err) {
			XNVME_DEBUG("FAILED: _ring_update(), err: %d", err);
			goto exit;
		}
	}

	queues = realloc(registry->queues, (registry->nqueues + 1) * sizeof(*queues));
	if (!queues) {
		err = -ENOMEM;
		goto exit;
	}
	queues[registry->nqueues++] = queue;
	registry->queues = queues;

	queue->dmabuf = registry;

exit:
	pthread_mutex_unlock(&g_registries_mutex);

	return err;
}

void
xnvme_be_liburing_dmabuf_detach(struct xnvme_queue_liburing *queue)
{
	struct xnvme_be_liburing_dmabuf *registry = queue->dmabuf;

	if (!registry) {
		return;
	}

	pthread_mutex_lock(&g_registries_mutex);

	for (uint32_t i = 0; i < registry->nqueues; ++i) {
		if (registry->queues[i] == queue) {
			registry->queues[i] = registry->queues[--registry->nqueues];
			break;
		}
	}

	pthread_mutex_unlock(&g_registries_mutex);

	queue->dmabuf = NULL;
}
#endif
