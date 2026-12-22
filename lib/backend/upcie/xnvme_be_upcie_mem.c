// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <xnvme_be.h>
#include <xnvme_buf.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>
#include <xnvme_dev.h>

/**
 * Allocate a buffer from the RTE's dmamem_heap.
 *
 * Offsets into the heap resolve to device addresses through the dmamem
 * translator, so the same allocation works whichever way the target is
 * attached; the caller hands the returned VA to the device as a PRP later.
 */
int
xnvme_be_upcie_heap_alloc(size_t nbytes, size_t align, size_t *offset)
{
	int err;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = dmamem_heap_alloc_aligned(
		&g_upcie_rte.mem.heap, nbytes,
		align ? align : dmamem_heap_alignment(&g_upcie_rte.mem.heap), offset);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return err;
}

void
xnvme_be_upcie_heap_free(size_t offset)
{
	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	dmamem_heap_free(&g_upcie_rte.mem.heap, offset);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);
}

static void *
xnvme_be_upcie_buf_alloc(const struct xnvme_dev *dev, size_t nbytes, uint64_t *phys)
{
	size_t offset = 0;
	void *buf;
	int err;

	if (g_upcie_rte.connection.alive) {
		struct xnvme_be_upcie_state *state =
			dev ? &xnvme_be_state(dev)->upcie_state : NULL;

		return xnvme_be_upcie_cplane_buf_alloc(state ? state->ctrlr : NULL, nbytes, phys);
	}

	err = xnvme_be_upcie_heap_alloc(nbytes, 0, &offset);
	if (err) {
		errno = -err;
		return NULL;
	}

	buf = dmamem_heap_at_va(&g_upcie_rte.mem.heap, offset);
	if (!buf) {
		xnvme_be_upcie_heap_free(offset);
		errno = EFAULT;
		return NULL;
	}

	if (phys) {
		*phys = dmamem_heap_at_iova(&g_upcie_rte.mem.heap, offset);
	}

	return buf;
}

static void
xnvme_be_upcie_buf_free(const struct xnvme_dev *dev, void *buf)
{
	size_t offset;

	if (!buf) {
		return;
	}

	if (g_upcie_rte.connection.alive) {
		struct xnvme_be_upcie_state *state =
			dev ? &xnvme_be_state(dev)->upcie_state : NULL;

		xnvme_be_upcie_cplane_buf_free(state ? state->ctrlr : NULL, buf);
		return;
	}

	offset = (size_t)((char *)buf - (char *)g_upcie_rte.mem.dmem->cpu_va);
	xnvme_be_upcie_heap_free(offset);
}

static int
xnvme_be_upcie_buf_vtophys(const struct xnvme_dev *XNVME_UNUSED(dev), void *buf, uint64_t *phys)
{
	*phys = dmamem_va_to_iova(xnvme_be_upcie_dmem_of(g_upcie_rte.mem.dmem, buf), buf);

	return 0;
}

static struct dmamem g_dmabuf_dmem;

static int
_in_heap(uint64_t heap, size_t heap_nbytes, void *vaddr, size_t nbytes)
{
	uint64_t va = (uint64_t)(uintptr_t)vaddr;

	return vaddr && (va >= heap) && (nbytes <= heap_nbytes) &&
	       ((va - heap) <= (heap_nbytes - nbytes));
}

int
xnvme_be_upcie_buf_reg_ref(struct dmamem *dmem, uint64_t heap, size_t heap_nbytes, void *vaddr,
			   size_t nbytes)
{
	struct xnvme_buf_reg *reg;
	int err;

	err = xnvme_buf_reg_find(dmem, vaddr, nbytes, &reg);
	if (!err) {
		reg->refs += 1;
		return 0;
	}
	if (err != -ENOENT) {
		return err;
	}

	if (_in_heap(heap, heap_nbytes, vaddr, nbytes)) {
		XNVME_DEBUG("INFO: vaddr(%p) is in the heap, as from xnvme_buf_alloc()", vaddr);
		return 0;
	}

	return -ENOENT;
}

/** The inode number of the file of `fd`, which tells one dma-buf from another; 0 on error */
static uint64_t
_dmabuf_ident(int fd)
{
	struct stat st;

	return fstat(fd, &st) ? 0 : (uint64_t)st.st_ino;
}

int
xnvme_be_upcie_dmabuf_check_base(struct dmamem *dmem, int fd, void *vaddr, size_t nbytes)
{
	struct xnvme_buf_reg *reg;

	if (xnvme_buf_reg_find(dmem, vaddr, nbytes, &reg)) {
		return 0;
	}
	if (reg->vaddr != vaddr) {
		XNVME_DEBUG("FAILED: vaddr(%p) is inside the range registered at %p", vaddr,
			    reg->vaddr);
		return -EBUSY;
	}
	if ((reg->nbytes != nbytes) || (reg->ident != _dmabuf_ident(fd))) {
		XNVME_DEBUG("FAILED: another dma-buf or memory is registered at vaddr(%p)", vaddr);
		return -EBUSY;
	}

	return 0;
}

void
xnvme_be_upcie_dmabuf_set_ident(struct dmamem *dmem, int fd, void *vaddr, size_t nbytes)
{
	struct xnvme_buf_reg *reg;

	if (!xnvme_buf_reg_find(dmem, vaddr, nbytes, &reg)) {
		reg->ident = _dmabuf_ident(fd);
	}
}

int
xnvme_be_upcie_buf_reg_unref(struct dmamem *dmem, uint64_t heap, size_t heap_nbytes, void *vaddr,
			     struct xnvme_buf_reg **last)
{
	struct xnvme_buf_reg *reg;
	int err;

	*last = NULL;

	err = xnvme_buf_reg_find(dmem, vaddr, 1, &reg);
	if ((err == -ENOENT) && _in_heap(heap, heap_nbytes, vaddr, 1)) {
		XNVME_DEBUG("INFO: vaddr(%p) was not registered, as from xnvme_buf_alloc()",
			    vaddr);
		return 0;
	}
	if (err) {
		XNVME_DEBUG("FAILED: vaddr(%p) is not registered", vaddr);
		return -EINVAL;
	}

	if (reg->refs > 1) {
		reg->refs -= 1;
		return 0;
	}
	*last = reg;

	return 0;
}

void
xnvme_be_upcie_buf_regs_term(void)
{
	struct xnvme_buf_reg *reg;

	while ((reg = xnvme_buf_reg_any(g_upcie_rte.mem.dmem))) {
		/* A server's address space outlives this process, so what is left must go */
		if (g_upcie_rte.connection.alive) {
			xnvme_be_upcie_ipc_client_unregister(reg->vaddr);
		}
		xnvme_buf_reg_remove(reg);
	}
}

static int
xnvme_be_upcie_buf_get_alignment(const struct xnvme_dev *XNVME_UNUSED(dev), size_t *align)
{
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}

	return xnvme_be_upcie_ipc_client_alignment(align);
}

/**
 * The dma-bufs registered on the upcie interface share one dmamem, since the heap's dmamem
 * translates the heap alone.
 */

/* Host memory and dma-bufs are registered under one address space, so neither may overlap the
 * other */
static int
_overlaps(struct dmamem *owner, void *vaddr, size_t nbytes)
{
	struct xnvme_buf_reg *reg;

	if (xnvme_buf_reg_find(owner, vaddr, nbytes, &reg) == -ENOENT) {
		return 0;
	}
	XNVME_DEBUG("FAILED: vaddr(%p) nbytes(%zu) overlaps a registration of the other kind",
		    vaddr, nbytes);

	return 1;
}

/* Mapped once however many devices register it, since they share the IOAS or container */
static int
xnvme_be_upcie_buf_register(const struct xnvme_dev *dev, void *vaddr, size_t nbytes)
{
	struct dmamem *dmem = g_upcie_rte.mem.dmem;
	size_t align;
	int err;

	/* Only a client of a server registers memory; the process that serves uses the heap */
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}

	err = xnvme_be_upcie_buf_reg_ref(dmem, (uint64_t)dmem->base_va, dmem->size, vaddr, nbytes);
	if (err != -ENOENT) {
		return err;
	}
	if (_overlaps(&g_dmabuf_dmem, vaddr, nbytes)) {
		return -EBUSY;
	}

	err = xnvme_be_upcie_buf_get_alignment(dev, &align);
	if (err) {
		return err;
	}
	if (!vaddr || !nbytes || ((uintptr_t)vaddr & (align - 1)) || (nbytes & (align - 1))) {
		XNVME_DEBUG("FAILED: vaddr(%p) nbytes(%zu) not aligned to align(%zu)", vaddr,
			    nbytes, align);
		return -EINVAL;
	}

	err = xnvme_be_upcie_ipc_client_register(vaddr, nbytes, -1);
	if (err) {
		XNVME_DEBUG("FAILED: registering vaddr(%p) nbytes(%zu); err(%d)", vaddr, nbytes,
			    err);
		return err;
	}

	err = xnvme_buf_reg_add(dmem, vaddr, nbytes, 0);
	if (err) {
		xnvme_be_upcie_ipc_client_unregister(vaddr);
	}

	return err;
}

static int
_host_unregister(const struct xnvme_dev *XNVME_UNUSED(dev), void *vaddr)
{
	struct dmamem *dmem = g_upcie_rte.mem.dmem;
	struct xnvme_buf_reg *last;
	int err;

	err = xnvme_be_upcie_buf_reg_unref(dmem, (uint64_t)dmem->base_va, dmem->size, vaddr,
					   &last);
	if (err || !last) {
		return err;
	}

	/* A server that went away took back its mappings with the connection */
	err = xnvme_be_upcie_ipc_client_unregister(last->vaddr);
	if (err && !__atomic_load_n(&g_upcie_rte.connection.gone, __ATOMIC_RELAXED)) {
		XNVME_DEBUG("FAILED: unmapping vaddr(%p); err(%d)", last->vaddr, err);
		return err;
	}
	xnvme_buf_reg_remove(last);

	return 0;
}

static int g_dmabuf_dmem_alive;

/**
 * Reads the registry's table rather than walking its list of registrations, which costs a command
 * a lookup per registration and which xnvme_buf_unregister() on another device changes
 */
struct dmamem *
xnvme_be_upcie_dmem_of(struct dmamem *dmem, void *buf)
{
	const struct dmamem_registry *registry = &g_dmabuf_dmem.registry;
	uint64_t slot;

	if (!__atomic_load_n(&g_dmabuf_dmem_alive, __ATOMIC_ACQUIRE)) {
		return dmem;
	}

	slot = (uint64_t)(uintptr_t)buf >> registry->gran_shift;
	if ((slot < registry->lut_capacity) && registry->lut_phys[slot]) {
		return &g_dmabuf_dmem;
	}

	return dmem;
}

void
xnvme_be_upcie_mem_describe(void *vaddr, size_t nbytes, struct xnvme_mem_info *mem)
{
	struct xnvme_buf_reg *reg;

	mem->kind = XNVME_MEM_KIND_HOST;
	mem->va = (uint64_t)(uintptr_t)vaddr;
	mem->nbytes = nbytes;
	mem->dmabuf_fd = -1;
	if (g_dmabuf_dmem_alive && !xnvme_buf_reg_find(&g_dmabuf_dmem, vaddr, nbytes, &reg)) {
		mem->kind = reg->mem_kind;
		mem->owner = reg->mem_owner;
		mem->dmabuf_offset = (uint64_t)((char *)vaddr - (char *)reg->vaddr);
	}
}

struct dmamem *
xnvme_be_upcie_dmem_of_iov(struct dmamem *dmem, struct iovec *dvec, size_t dvec_cnt)
{
	struct dmamem *first = xnvme_be_upcie_dmem_of(dmem, dvec[0].iov_base);

	for (size_t i = 1; i < dvec_cnt; ++i) {
		if (xnvme_be_upcie_dmem_of(dmem, dvec[i].iov_base) != first) {
			return NULL;
		}
	}

	return first;
}

static int
_dmabuf_dmem_init(void)
{
	int err;

	if (__atomic_load_n(&g_dmabuf_dmem_alive, __ATOMIC_ACQUIRE)) {
		return 0;
	}

	memset(&g_dmabuf_dmem, 0, sizeof(g_dmabuf_dmem));
	err = dmamem_registry_init(&g_dmabuf_dmem.registry, 4096, xnvme_be_upcie_va_bits(), NULL,
				   NULL, NULL, NULL);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_registry_init(); err(%d)", err);
		return err;
	}
	g_dmabuf_dmem.fd = -1;
	g_dmabuf_dmem.backing = DMAMEM_BACKING_DMABUF;
	g_dmabuf_dmem.translator = DMAMEM_XLATE_LUT;
	__atomic_store_n(&g_dmabuf_dmem_alive, 1, __ATOMIC_RELEASE);

	return 0;
}

void
xnvme_be_upcie_dmabufs_term(void)
{
	struct xnvme_buf_reg *reg;

	if (!__atomic_load_n(&g_dmabuf_dmem_alive, __ATOMIC_ACQUIRE)) {
		return;
	}

	while ((reg = xnvme_buf_reg_any(&g_dmabuf_dmem))) {
		xnvme_buf_reg_remove(reg);
	}
	dmamem_registry_term(&g_dmabuf_dmem.registry);
	__atomic_store_n(&g_dmabuf_dmem_alive, 0, __ATOMIC_RELEASE);
}

static int
xnvme_be_upcie_buf_register_dmabuf(const struct xnvme_dev *XNVME_UNUSED(dev), int fd, void *vaddr,
				   enum xnvme_mem_kind kind, uint32_t owner)
{
	struct xnvme_buf_reg *reg;
	size_t nbytes;
	off_t size;
	int err;

	/* Only a client of a server registers memory; the process that serves uses the heap */
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}

	size = lseek(fd, 0, SEEK_END);
	if (size <= 0) {
		XNVME_DEBUG("FAILED: lseek(dma-buf), errno: %d", errno);
		return size ? -errno : -EINVAL;
	}
	nbytes = (size_t)size;
	if (((uintptr_t)vaddr | nbytes) & 4095) {
		XNVME_DEBUG("FAILED: vaddr(%p) nbytes(%zu) not aligned to 4096", vaddr, nbytes);
		return -EINVAL;
	}

	err = _dmabuf_dmem_init();
	if (err) {
		return err;
	}

	if (_overlaps(g_upcie_rte.mem.dmem, vaddr, nbytes)) {
		return -EBUSY;
	}
	err = xnvme_be_upcie_dmabuf_check_base(&g_dmabuf_dmem, fd, vaddr, nbytes);
	if (!err && !xnvme_buf_reg_find(&g_dmabuf_dmem, vaddr, nbytes, &reg) &&
	    ((reg->mem_kind != (uint32_t)kind) || (reg->mem_owner != owner))) {
		XNVME_DEBUG("FAILED: registered as kind(%u) owner(0x%x) already", reg->mem_kind,
			    reg->mem_owner);
		return -EINVAL;
	}
	err = err ? err : xnvme_be_upcie_buf_reg_ref(&g_dmabuf_dmem, 0, 0, vaddr, nbytes);
	/* The server maps a registration for every controller it serves */
	if (err != -ENOENT) {
		return err;
	}

	err = xnvme_be_upcie_ipc_client_register(vaddr, nbytes, fd);
	if (err) {
		return err;
	}
	err = xnvme_buf_reg_add_xfer(&g_dmabuf_dmem, vaddr, nbytes, 0,
				     xnvme_buf_xfer_probe_dmabuf(vaddr, kind));
	if (err) {
		xnvme_be_upcie_ipc_client_unregister(vaddr);
		return err;
	}
	if (!xnvme_buf_reg_find(&g_dmabuf_dmem, vaddr, nbytes, &reg)) {
		reg->mem_kind = kind;
		reg->mem_owner = owner;
	}
	xnvme_be_upcie_dmabuf_set_ident(&g_dmabuf_dmem, fd, vaddr, nbytes);

	return 0;
}

static int
_dmabuf_unregister(const struct xnvme_dev *XNVME_UNUSED(dev), void *vaddr)
{
	struct xnvme_buf_reg *last;
	int err;

	err = xnvme_be_upcie_buf_reg_unref(&g_dmabuf_dmem, 0, 0, vaddr, &last);
	if (err || !last) {
		return err;
	}

	/* Removed even when the server returns an error */
	err = xnvme_be_upcie_ipc_client_unregister(last->vaddr);
	xnvme_buf_reg_remove(last);

	return err;
}

static int
xnvme_be_upcie_buf_unregister(const struct xnvme_dev *dev, void *vaddr)
{
	struct xnvme_buf_reg *reg;

	if (__atomic_load_n(&g_dmabuf_dmem_alive, __ATOMIC_ACQUIRE) &&
	    !xnvme_buf_reg_find(&g_dmabuf_dmem, vaddr, 1, &reg)) {
		return _dmabuf_unregister(dev, vaddr);
	}

	return _host_unregister(dev, vaddr);
}

#endif

struct xnvme_be_mem g_xnvme_be_upcie_mem = {
	.id = "upcie",
#ifdef XNVME_BE_UPCIE_ENABLED
	.buf_alloc = xnvme_be_upcie_buf_alloc,
	.buf_realloc = xnvme_be_nosys_buf_realloc,
	.buf_free = xnvme_be_upcie_buf_free,
	.buf_vtophys = xnvme_be_upcie_buf_vtophys,
	.buf_register = xnvme_be_upcie_buf_register,
	.buf_register_dmabuf = xnvme_be_upcie_buf_register_dmabuf,
	.buf_unregister = xnvme_be_upcie_buf_unregister,
	.buf_get_alignment = xnvme_be_upcie_buf_get_alignment,
#else
	.buf_alloc = xnvme_be_nosys_buf_alloc,
	.buf_realloc = xnvme_be_nosys_buf_realloc,
	.buf_free = xnvme_be_nosys_buf_free,
	.buf_vtophys = xnvme_be_nosys_buf_vtophys,
	.buf_register = xnvme_be_nosys_buf_register,
	.buf_unregister = xnvme_be_nosys_buf_unregister,
#endif
};
