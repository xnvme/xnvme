// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <libxnvme.h>
#include <xnvme_cmd.h>
#include <xnvme_dev.h>
#include <xnvme_be.h>
#include <xnvme_host_buf.h>
#include <xnvme_cuda_buf.h>
#include <xnvme_hip_buf.h>
#include <xnvme_lock.h>
#include <xnvme_buf.h>

#ifdef XNVME_PLATFORM_LINUX_ENABLED
#include <sys/vfs.h>
#include <linux/magic.h>
#endif
#ifdef WIN32
#include <windows.h>

static size_t
_pagesize(void)
{
	SYSTEM_INFO si;

	GetSystemInfo(&si);

	return si.dwPageSize;
}
#else
#include <unistd.h>

static size_t
_pagesize(void)
{
	long pagesize = sysconf(_SC_PAGESIZE);

	return (pagesize > 0) ? (size_t)pagesize : 0;
}
#endif

void *
xnvme_buf_virt_alloc(size_t alignment, size_t nbytes)
{
	if (!nbytes) {
		errno = EINVAL;
		XNVME_DEBUG("FAILED: invalid value for nbytes: '%zu')", nbytes);
		return NULL;
	}
	// nbytes has to be a multiple of alignment. Therefore, we round up to the nearest
	// multiple.
	nbytes = (1 + ((nbytes - 1) / alignment)) * (alignment);
#ifdef WIN32
	return _aligned_malloc(nbytes, alignment);
#else
	return aligned_alloc(alignment, nbytes);
#endif
}

void *
xnvme_buf_virt_realloc(void *XNVME_UNUSED(buf), size_t XNVME_UNUSED(alignment),
		       size_t XNVME_UNUSED(nbytes))
{
	errno = ENOSYS;
	return NULL;
}

void
xnvme_buf_virt_free(void *buf)
{
#ifdef WIN32
	_aligned_free(buf);
#else
	free(buf);
#endif
}

void *
xnvme_buf_phys_alloc(const struct xnvme_dev *dev, size_t nbytes, uint64_t *phys)
{
	void *buf;
	int err;

	xnvme_lock();
	buf = dev->be.mem.buf_alloc(dev, nbytes, phys);
	err = errno;
	xnvme_unlock();
	errno = err;

	return buf;
}

void *
xnvme_buf_phys_realloc(const struct xnvme_dev *dev, void *buf, size_t nbytes, uint64_t *phys)
{
	void *new_buf;
	int err;

	xnvme_lock();
	new_buf = dev->be.mem.buf_realloc(dev, buf, nbytes, phys);
	err = errno;
	xnvme_unlock();
	errno = err;

	return new_buf;
}

void
xnvme_buf_phys_free(const struct xnvme_dev *dev, void *buf)
{
	xnvme_lock();
	dev->be.mem.buf_free(dev, buf);
	xnvme_unlock();
}

int
xnvme_buf_vtophys(const struct xnvme_dev *dev, void *buf, uint64_t *phys)
{
	int err;

	xnvme_lock();
	err = dev->be.mem.buf_vtophys(dev, buf, phys);
	xnvme_unlock();

	return err;
}

void *
xnvme_buf_alloc(const struct xnvme_dev *dev, size_t nbytes)
{
	return xnvme_buf_phys_alloc(dev, nbytes, NULL);
}

void *
xnvme_buf_realloc(const struct xnvme_dev *dev, void *buf, size_t nbytes)
{
	return xnvme_buf_phys_realloc(dev, buf, nbytes, NULL);
}

void
xnvme_buf_free(const struct xnvme_dev *dev, void *buf)
{
	xnvme_buf_phys_free(dev, buf);
}

static enum xnvme_buf_xfer
_xfer_of_pair(const void *a, const void *b)
{
	enum xnvme_buf_xfer xfer = xnvme_buf_xfer_of(a);

	return (xfer != XNVME_BUF_XFER_CPU) ? xfer : xnvme_buf_xfer_of(b);
}

int
xnvme_buf_clear(void *buf, size_t nbytes)
{
	switch (xnvme_buf_xfer_of(buf)) {
	case XNVME_BUF_XFER_CUDA:
		return xnvme_cuda_buf_clear(buf, nbytes);
	case XNVME_BUF_XFER_HIP:
		return xnvme_hip_buf_clear(buf, nbytes);
	case XNVME_BUF_XFER_CPU:
		break;
	}

	return xnvme_host_buf_clear(buf, nbytes);
}

int
xnvme_buf_memcpy(void *dst, const void *src, size_t nbytes)
{
	switch (_xfer_of_pair(dst, src)) {
	case XNVME_BUF_XFER_CUDA:
		return xnvme_cuda_buf_memcpy(dst, src, nbytes);
	case XNVME_BUF_XFER_HIP:
		return xnvme_hip_buf_memcpy(dst, src, nbytes);
	case XNVME_BUF_XFER_CPU:
		break;
	}

	return xnvme_host_buf_memcpy(dst, src, nbytes);
}

/**
 * Helper function writing/reading given buf to/from file. When mode has
 * O_WRONLY, the given buffer is written to file, otherwise, it is read.
 *
 * NOTE: this depends on POSIX syscalls
 */
static int
fdio_func(void *buf, size_t nbytes, const char *path, struct xnvme_opts *opts)
{
	struct xnvme_cmd_ctx ctx = {0};
	struct xnvme_dev *fh = NULL;
	size_t transferred = 0;
	int err = 0;

	fh = xnvme_file_open(path, opts);
	if (fh == NULL) {
		XNVME_DEBUG("FAILED: xnvme_file_open(), errno: %d", errno);
		return -errno;
	}

	xnvme_dev_get_cmd_ctx(fh, &ctx);

	while (transferred < nbytes) {
		const size_t remain = nbytes - transferred;
		size_t nbytes_call = remain < SSIZE_MAX ? remain : SSIZE_MAX;

		if (opts->wronly) {
			err = xnvme_file_pwrite(&ctx, buf + transferred, nbytes_call, transferred);
		} else {
			err = xnvme_file_pread(&ctx, buf + transferred, nbytes_call, transferred);
		}
		if (err) {
			XNVME_DEBUG("FAILED: opts->wronly: %d, cpl.dw0_1: %" PRIu64 ", errno: %d",
				    opts->wronly, xnvme_cmd_cpl_get_dw0_1(&ctx.cpl), errno);
			xnvme_file_close(fh);
			return -errno;
		}

		// when reading, break at end of file
		if (!opts->wronly && xnvme_cmd_cpl_get_dw0_1(&ctx.cpl) == 0) {
			break;
		}

		transferred += xnvme_cmd_cpl_get_dw0_1(&ctx.cpl);
	}

	err = xnvme_file_close(fh);
	if (err) {
		XNVME_DEBUG("FAILED: opts->wronly: %d, err: %d, errno: %d", opts->wronly, err,
			    errno);
		return -errno;
	}

	return 0;
}

int
xnvme_buf_from_file(void *buf, size_t nbytes, const char *path)
{
	struct xnvme_opts opts = {
		.rdonly = 1,
	};

	return fdio_func(buf, nbytes, path, &opts);
}

int
xnvme_buf_to_file(void *buf, size_t nbytes, const char *path)
{
	struct xnvme_opts opts = {
		.create = 1,
		.wronly = 1,
		.create_mode = S_IWUSR | S_IRUSR,
	};

	return fdio_func(buf, nbytes, path, &opts);
}

int
xnvme_buf_fill(void *buf, size_t nbytes, const char *content)
{
	switch (xnvme_buf_xfer_of(buf)) {
	case XNVME_BUF_XFER_CUDA:
		return xnvme_cuda_buf_fill(buf, nbytes, content);
	case XNVME_BUF_XFER_HIP:
		return xnvme_hip_buf_fill(buf, nbytes, content);
	case XNVME_BUF_XFER_CPU:
		break;
	}

	return xnvme_host_buf_fill(buf, nbytes, content);
}

static int
_diff(const void *expected, const void *actual, size_t nbytes, size_t *diff, bool print)
{
	switch (_xfer_of_pair(expected, actual)) {
	case XNVME_BUF_XFER_CUDA:
		return xnvme_cuda_buf_diff(expected, actual, nbytes, diff, print);
	case XNVME_BUF_XFER_HIP:
		return xnvme_hip_buf_diff(expected, actual, nbytes, diff, print);
	case XNVME_BUF_XFER_CPU:
		break;
	}

	return xnvme_host_buf_diff(expected, actual, nbytes, diff, print);
}

int
xnvme_buf_diff(const void *expected, const void *actual, size_t nbytes, size_t *diff)
{
	return _diff(expected, actual, nbytes, diff, false);
}

int
xnvme_buf_diff_pr(const void *expected, const void *actual, size_t nbytes, int XNVME_UNUSED(opts))
{
	size_t diff = 0;

	return _diff(expected, actual, nbytes, &diff, true);
}

enum xnvme_buf_xfer
xnvme_buf_xfer_probe(const void *vaddr)
{
	if (xnvme_buf_is_cuda(vaddr)) {
		return XNVME_BUF_XFER_CUDA;
	}
	if (xnvme_buf_is_hip(vaddr)) {
		return XNVME_BUF_XFER_HIP;
	}

	return XNVME_BUF_XFER_CPU;
}

enum xnvme_buf_xfer
xnvme_buf_xfer_probe_dmabuf(const void *vaddr, enum xnvme_mem_kind kind)
{
	return (kind == XNVME_MEM_KIND_HOST) ? XNVME_BUF_XFER_CPU : xnvme_buf_xfer_probe(vaddr);
}

int
xnvme_buf_export_dmabuf(void *vaddr, enum xnvme_buf_xfer xfer, void **base, size_t *nbytes,
			int *fd, uint64_t *offset)
{
	size_t dmabuf_nbytes = 0;
	int err;

	switch (xfer) {
	case XNVME_BUF_XFER_CUDA:
		*offset = 0;
		err = xnvme_cuda_buf_get_range(vaddr, base, nbytes);
		return err ? err : xnvme_cuda_buf_export_dmabuf(*base, *nbytes, fd);
	case XNVME_BUF_XFER_HIP:
		err = xnvme_hip_buf_get_range(vaddr, base, nbytes);
		if (err) {
			return err;
		}

		return xnvme_hip_buf_export_dmabuf(*base, *nbytes, fd, offset, &dmabuf_nbytes);
	case XNVME_BUF_XFER_CPU:
		break;
	}

	XNVME_DEBUG("FAILED: vaddr(%p) is neither CUDA nor HIP device memory", vaddr);

	return -EINVAL;
}

int
xnvme_buf_register(const struct xnvme_dev *dev, void *vaddr, size_t nbytes)
{
	int err;

	xnvme_lock();
	err = dev->be.mem.buf_register(dev, vaddr, nbytes);
	xnvme_unlock();

	return err;
}

#ifdef XNVME_PLATFORM_LINUX_ENABLED
/*
 * The kind of memory an exporter's dma-bufs hold, by the name /proc/self/fdinfo gives the
 * exporter; only exporters whose memory is of one kind. Every DRM driver exports as "drm", and
 * the NVIDIA driver as "nv_dmabuf", for memory in VRAM and in system memory alike.
 */
static const struct {
	const char *exp_name;
	enum xnvme_mem_kind kind;
} g_exporters[] = {
	{"udmabuf", XNVME_MEM_KIND_HOST},
	{"vfio_pci_core", XNVME_MEM_KIND_DEVICE},
};

/* The kind of memory the exporter of the dma-buf 'fd' holds, or NONE when not known */
static enum xnvme_mem_kind
_dmabuf_exporter_kind(int fd)
{
	enum xnvme_mem_kind kind = XNVME_MEM_KIND_NONE;
	char path[64], line[128];
	FILE *fdinfo;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	fdinfo = fopen(path, "r");
	if (!fdinfo) {
		return kind;
	}
	while (fgets(line, sizeof(line), fdinfo)) {
		char name[64];

		if (sscanf(line, "exp_name: %63s", name) != 1) {
			continue;
		}
		for (size_t i = 0; i < sizeof(g_exporters) / sizeof(*g_exporters); ++i) {
			if (!strcmp(name, g_exporters[i].exp_name)) {
				kind = g_exporters[i].kind;
			}
		}
		break;
	}
	fclose(fdinfo);

	return kind;
}
#endif

int
xnvme_buf_register_dmabuf(const struct xnvme_dev *dev, const struct xnvme_mem_info *mem)
{
	void *vaddr;
	int err;

	if (!dev || !mem || !mem->va || !mem->nbytes || (mem->dmabuf_fd < 0) ||
	    mem->dmabuf_offset || mem->rsvd[0] || mem->rsvd[1] || mem->rsvd[2]) {
		return -EINVAL;
	}
	switch (mem->kind) {
	case XNVME_MEM_KIND_HOST:
		if (mem->owner) {
			XNVME_DEBUG("FAILED: owner(0x%x) of host memory", mem->owner);
			return -EINVAL;
		}
		break;
	case XNVME_MEM_KIND_DEVICE:
		break;
	default:
		XNVME_DEBUG("FAILED: kind(%u) is neither HOST nor DEVICE", mem->kind);
		return -EINVAL;
	}
	if ((uint64_t)(uintptr_t)mem->va != mem->va) {
		return -EINVAL;
	}
	vaddr = (void *)(uintptr_t)mem->va;
	if (!dev->be.mem.buf_register_dmabuf) {
		return -ENOSYS;
	}
#ifdef XNVME_PLATFORM_LINUX_ENABLED
	{
		enum xnvme_mem_kind exporter;
		struct statfs fs;
		off_t size;

		if (fstatfs(mem->dmabuf_fd, &fs)) {
			return -errno;
		}
		if (fs.f_type != DMA_BUF_MAGIC) {
			XNVME_DEBUG("FAILED: fd(%d) is not a dma-buf", mem->dmabuf_fd);
			return -EINVAL;
		}
		size = lseek(mem->dmabuf_fd, 0, SEEK_END);
		if ((size < 0) || ((uint64_t)size != mem->nbytes)) {
			XNVME_DEBUG("FAILED: nbytes(%" PRIu64 ") but the dma-buf has %lld bytes",
				    mem->nbytes, (long long)size);
			return -EINVAL;
		}
		exporter = _dmabuf_exporter_kind(mem->dmabuf_fd);
		if (exporter && ((uint32_t)exporter != mem->kind)) {
			XNVME_DEBUG("FAILED: kind(%u) but the exporter's memory is of kind(%d)",
				    mem->kind, exporter);
			return -EINVAL;
		}
	}
#endif

	xnvme_lock();
	err = dev->be.mem.buf_register_dmabuf(dev, mem->dmabuf_fd, vaddr,
					      (enum xnvme_mem_kind)mem->kind, mem->owner);
	xnvme_unlock();

	return err;
}

int
xnvme_buf_unregister(const struct xnvme_dev *dev, void *vaddr)
{
	int err;

	xnvme_lock();
	err = dev->be.mem.buf_unregister(dev, vaddr);
	xnvme_unlock();

	return err;
}

int
xnvme_buf_get_alignment(const struct xnvme_dev *dev, size_t *align)
{
	size_t got = 0;
	int err;

	if (!dev || !align) {
		return -EINVAL;
	}
	if (!dev->be.mem.buf_get_alignment) {
		return -ENOSYS;
	}

	err = dev->be.mem.buf_get_alignment(dev, &got);
	if (err) {
		return err;
	}

	*align = (got < sizeof(void *)) ? sizeof(void *) : got;

	return 0;
}

int
xnvme_buf_get_props(const void *vaddr, size_t nbytes, struct xnvme_buf_props *props)
{
	if (!props || !nbytes || (nbytes > UINTPTR_MAX - (uintptr_t)vaddr)) {
		return -EINVAL;
	}

	memset(props, 0, sizeof(*props));
	props->numa_node = -1;

	return xnvme_host_buf_get_props(vaddr, nbytes, props);
}

int
xnvme_buf_noreg_register(const struct xnvme_dev *XNVME_UNUSED(dev), void *vaddr, size_t nbytes)
{
	if (!vaddr || !nbytes) {
		XNVME_DEBUG("FAILED: invalid vaddr(%p) or nbytes(%zu)", vaddr, nbytes);
		return -EINVAL;
	}

	XNVME_DEBUG("INFO: vaddr(%p) needs no registering", vaddr);

	return 0;
}

int
xnvme_buf_noreg_unregister(const struct xnvme_dev *XNVME_UNUSED(dev), void *vaddr)
{
	if (!vaddr) {
		XNVME_DEBUG("FAILED: invalid vaddr(%p)", vaddr);
		return -EINVAL;
	}

	return 0;
}

int
xnvme_buf_noreg_get_alignment(const struct xnvme_dev *dev, size_t *align)
{
	size_t pagesize;

	// The OS copies the payload of buffered IO, so any alignment serves
	if (!dev->opts.direct) {
		*align = sizeof(void *);
		return 0;
	}

	/*
	 * The OS refuses a payload of direct IO that is not aligned to what the device or the file
	 * system needs, which a page satisfies
	 */
	pagesize = _pagesize();
	if (!pagesize) {
		XNVME_DEBUG("FAILED: retrieving the page size");
		return -EIO;
	}
	*align = pagesize;

	return 0;
}

static struct xnvme_buf_reg *g_regs;
static uint32_t g_regs_xfer; ///< Count of registrations whose xfer is not XNVME_BUF_XFER_CPU

/*
 * Guards g_regs for xnvme_buf_xfer_of(), so the buffer helpers do not wait on xnvme_lock(), which
 * an admin command or a device open holds throughout
 */
static pthread_mutex_t g_regs_lock = PTHREAD_MUTEX_INITIALIZER;

enum xnvme_buf_xfer
xnvme_buf_xfer_of(const void *vaddr)
{
	enum xnvme_buf_xfer xfer = XNVME_BUF_XFER_CPU;
	uintptr_t at = (uintptr_t)vaddr;

	if (!__atomic_load_n(&g_regs_xfer, __ATOMIC_ACQUIRE)) {
		return XNVME_BUF_XFER_CPU;
	}

	pthread_mutex_lock(&g_regs_lock);
	for (struct xnvme_buf_reg *cur = g_regs; cur; cur = cur->next) {
		uintptr_t lo = (uintptr_t)cur->vaddr;

		if ((cur->xfer != XNVME_BUF_XFER_CPU) && (at >= lo) && (at - lo < cur->nbytes)) {
			xfer = cur->xfer;
			break;
		}
	}
	pthread_mutex_unlock(&g_regs_lock);

	return xfer;
}

int
xnvme_buf_reg_find(const void *owner, const void *vaddr, size_t nbytes, struct xnvme_buf_reg **reg)
{
	uintptr_t lo = (uintptr_t)vaddr, hi = lo + nbytes;

	for (struct xnvme_buf_reg *cur = g_regs; cur; cur = cur->next) {
		uintptr_t cur_lo = (uintptr_t)cur->vaddr, cur_hi = cur_lo + cur->nbytes;

		if ((cur->owner != owner) || (hi <= cur_lo) || (lo >= cur_hi)) {
			continue;
		}
		if ((lo >= cur_lo) && (hi <= cur_hi)) {
			*reg = cur;
			return 0;
		}

		XNVME_DEBUG("FAILED: vaddr(%p, %zu) overlaps registered(%p, %zu)", vaddr, nbytes,
			    cur->vaddr, cur->nbytes);
		return -EBUSY;
	}

	return -ENOENT;
}

int
xnvme_buf_reg_add(const void *owner, void *vaddr, size_t nbytes, uint64_t priv)
{
	return xnvme_buf_reg_add_xfer(owner, vaddr, nbytes, priv, XNVME_BUF_XFER_CPU);
}

int
xnvme_buf_reg_add_xfer(const void *owner, void *vaddr, size_t nbytes, uint64_t priv,
		       enum xnvme_buf_xfer xfer)
{
	struct xnvme_buf_reg *reg;

	reg = calloc(1, sizeof(*reg));
	if (!reg) {
		return -ENOMEM;
	}

	reg->owner = owner;
	reg->vaddr = vaddr;
	reg->nbytes = nbytes;
	reg->priv = priv;
	reg->refs = 1;
	reg->xfer = xfer;
	pthread_mutex_lock(&g_regs_lock);
	reg->next = g_regs;
	g_regs = reg;
	if (xfer != XNVME_BUF_XFER_CPU) {
		__atomic_add_fetch(&g_regs_xfer, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&g_regs_lock);

	return 0;
}

struct xnvme_buf_reg *
xnvme_buf_reg_any(const void *owner)
{
	for (struct xnvme_buf_reg *cur = g_regs; cur; cur = cur->next) {
		if (cur->owner == owner) {
			return cur;
		}
	}

	return NULL;
}

void
xnvme_buf_reg_remove(struct xnvme_buf_reg *reg)
{
	pthread_mutex_lock(&g_regs_lock);
	for (struct xnvme_buf_reg **link = &g_regs; *link; link = &(*link)->next) {
		if (*link == reg) {
			*link = reg->next;
			if (reg->xfer != XNVME_BUF_XFER_CPU) {
				__atomic_sub_fetch(&g_regs_xfer, 1, __ATOMIC_RELEASE);
			}
			pthread_mutex_unlock(&g_regs_lock);
			free(reg);
			return;
		}
	}
	pthread_mutex_unlock(&g_regs_lock);
}
