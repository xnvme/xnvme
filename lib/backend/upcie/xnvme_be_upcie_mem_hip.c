// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <errno.h>
#include <unistd.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_hip_buf.h>
#include <xnvme_dev.h>
#include <xnvme_be_state.h>
#include <xnvme_buf.h>

static void *
xnvme_be_upcie_hip_buf_alloc(const struct xnvme_dev *dev, size_t nbytes, uint64_t *phys)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	void *buf;

	buf = hipmem_dma_malloc(&g_upcie_hip_rte.hip_heap, nbytes);
	if (!buf) {
		errno = ENOMEM;
		return NULL;
	}
	if (phys) {
		*phys = dmamem_va_to_iova(state->dmem, buf);
	}

	return buf;
}

static void
xnvme_be_upcie_hip_buf_free(const struct xnvme_dev *XNVME_UNUSED(dev), void *buf)
{
	hipmem_dma_free(&g_upcie_hip_rte.hip_heap, buf);
}

static int
xnvme_be_upcie_hip_buf_vtophys(const struct xnvme_dev *dev, void *buf, uint64_t *phys)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	*phys = dmamem_va_to_iova(state->dmem, buf);
	if (!*phys) {
		XNVME_DEBUG("FAILED: buf(%p) is neither heap nor registered", buf);
		return -EINVAL;
	}

	return 0;
}

/**
 * ROCm exports the dma-buf of the whole buffer object a range lies in, and small
 * allocations share an object. So the server is given the object, once for a
 * controller, and the registration of a range holds where the range starts in its
 * object: the ranges of one object share what the server has
 */
static int
_served_map(const struct xnvme_be_upcie_state *state, void *vaddr, size_t nbytes, uint64_t *offset)
{
	const uint32_t page_size = (uint32_t)g_upcie_hip_rte.hip_config.device_pagesize;
	size_t object_nbytes = 0;
	int dmabuf_fd = -1;
	void *object;
	int err = 0;

	if (!nbytes || ((uintptr_t)vaddr & (page_size - 1)) || (nbytes & (page_size - 1))) {
		XNVME_DEBUG("FAILED: vaddr(%p) nbytes(%zu) is not whole pages of page_size(%u)",
			    vaddr, nbytes, page_size);
		return -EINVAL;
	}

	err = xnvme_hip_buf_export_dmabuf(vaddr, nbytes, &dmabuf_fd, offset, &object_nbytes);
	if (err) {
		return err;
	}
	object = (char *)vaddr - *offset;

	if (!xnvme_be_upcie_served_mem_reaches(state->ctrlr, object)) {
		err = xnvme_be_upcie_served_mem_map(state->dmem, state->ctrlr, dmabuf_fd, object,
						    object_nbytes, page_size);
	}
	close(dmabuf_fd);

	return err;
}

/* The server keeps an object while another registered range lies in it */
static int
_served_unmap(const struct xnvme_be_upcie_state *state, void *object,
	      const struct xnvme_buf_reg *last)
{
	for (struct xnvme_buf_reg *reg = xnvme_buf_reg_any(state->dmem); reg; reg = reg->next) {
		if ((reg != last) && (reg->owner == state->dmem) &&
		    (((char *)reg->vaddr - reg->priv) == (char *)object)) {
			return 0;
		}
	}

	return xnvme_be_upcie_served_mem_unmap(state->dmem, object);
}

static int
_map(const struct xnvme_dev *dev, void *vaddr, size_t nbytes, uint64_t *offset)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	*offset = 0;
	if (!g_upcie_rte.connection.alive) {
		return xnvme_be_upcie_dmamem_map(state->dmem, vaddr, nbytes, NULL);
	}

	return _served_map(state, vaddr, nbytes, offset);
}

static int
_unmap(const struct xnvme_dev *dev, void *vaddr, uint64_t offset, const struct xnvme_buf_reg *last)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

	if (g_upcie_rte.connection.alive) {
		return _served_unmap(state, (char *)vaddr - offset, last);
	}

	return xnvme_be_upcie_dmamem_unmap(state->dmem, vaddr);
}

/* Served, an object is installed for the controllers a range in it was registered through only */
static int
_reach(const struct xnvme_dev *dev, void *vaddr, size_t nbytes)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_buf_reg *reg;
	uint64_t offset;
	int err;

	if (!g_upcie_rte.connection.alive ||
	    xnvme_buf_reg_find(state->dmem, vaddr, nbytes, &reg) ||
	    xnvme_be_upcie_served_mem_reaches(state->ctrlr, (char *)reg->vaddr - reg->priv)) {
		return 0;
	}

	err = _map(dev, reg->vaddr, reg->nbytes, &offset);
	if (err) {
		reg->refs -= 1;
	}

	return err;
}

static int
_add(const struct xnvme_dev *dev, void *vaddr, size_t nbytes, uint64_t offset,
     enum xnvme_buf_xfer xfer)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int err;

	err = xnvme_buf_reg_add_xfer(state->dmem, vaddr, nbytes, offset, xfer);
	if (err) {
		_unmap(dev, vaddr, offset, NULL);
	}

	return err;
}

static int
xnvme_be_upcie_hip_buf_register_dmabuf(const struct xnvme_dev *dev, int fd, void *vaddr,
				       enum xnvme_mem_kind XNVME_UNUSED(kind),
				       uint32_t XNVME_UNUSED(owner))
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	size_t nbytes;
	off_t size;
	int err;

	if (!g_upcie_rte.connection.alive) {
		XNVME_DEBUG("FAILED: registering a dma-buf takes a server");
		return -ENOSYS;
	}

	size = lseek(fd, 0, SEEK_END);
	if (size <= 0) {
		XNVME_DEBUG("FAILED: lseek(dma-buf), errno: %d", errno);
		return size ? -errno : -EINVAL;
	}
	nbytes = (size_t)size;

	err = xnvme_be_upcie_dmabuf_check_base(state->dmem, fd, vaddr, nbytes);
	err = err ? err : xnvme_be_upcie_buf_reg_ref(state->dmem, 0, 0, vaddr, nbytes);
	if (err != -ENOENT) {
		struct xnvme_buf_reg *reg;

		if (err || xnvme_be_upcie_served_mem_reaches(state->ctrlr, vaddr)) {
			return err;
		}
		err = xnvme_be_upcie_served_mem_map(
			state->dmem, state->ctrlr, fd, vaddr, nbytes,
			(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize);
		if (err && !xnvme_buf_reg_find(state->dmem, vaddr, nbytes, &reg)) {
			reg->refs -= 1;
		}
		return err;
	}

	err = xnvme_be_upcie_served_mem_map(state->dmem, state->ctrlr, fd, vaddr, nbytes,
					    (uint32_t)g_upcie_hip_rte.hip_config.device_pagesize);
	if (err) {
		return err;
	}

	err = _add(dev, vaddr, nbytes, 0, xnvme_buf_xfer_probe(vaddr));
	if (!err) {
		xnvme_be_upcie_dmabuf_set_ident(state->dmem, fd, vaddr, nbytes);
	}

	return err;
}

static int
xnvme_be_upcie_hip_buf_register(const struct xnvme_dev *dev, void *vaddr, size_t nbytes)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	uint64_t offset;
	int err;

	err = xnvme_be_upcie_buf_reg_ref(state->dmem, g_upcie_hip_rte.hip_heap.vaddr,
					 g_upcie_hip_rte.hip_heap.size, vaddr, nbytes);
	if (err != -ENOENT) {
		return err ? err : _reach(dev, vaddr, nbytes);
	}

	err = _map(dev, vaddr, nbytes, &offset);
	if (err) {
		return err;
	}

	return _add(dev, vaddr, nbytes, offset, XNVME_BUF_XFER_HIP);
}

static int
xnvme_be_upcie_hip_buf_unregister(const struct xnvme_dev *dev, void *vaddr)
{
	const struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_buf_reg *last;
	int err;

	err = xnvme_be_upcie_buf_reg_unref(state->dmem, g_upcie_hip_rte.hip_heap.vaddr,
					   g_upcie_hip_rte.hip_heap.size, vaddr, &last);
	if (err || !last) {
		return err;
	}

	err = _unmap(dev, last->vaddr, last->priv, last);
	/* Served, the range is forgotten even when the server keeps it */
	if (err && !g_upcie_rte.connection.alive) {
		return err;
	}
	xnvme_buf_reg_remove(last);

	return err;
}

static int
xnvme_be_upcie_hip_buf_get_alignment(const struct xnvme_dev *XNVME_UNUSED(dev), size_t *align)
{
	*align = g_upcie_hip_rte.hip_config.device_pagesize;

	return 0;
}

#endif

struct xnvme_be_mem g_xnvme_be_upcie_mem_hip = {
	.id = "upcie-hip",
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
	.buf_alloc = xnvme_be_upcie_hip_buf_alloc,
	.buf_realloc = xnvme_be_nosys_buf_realloc,
	.buf_free = xnvme_be_upcie_hip_buf_free,
	.buf_vtophys = xnvme_be_upcie_hip_buf_vtophys,
	.buf_register = xnvme_be_upcie_hip_buf_register,
	.buf_register_dmabuf = xnvme_be_upcie_hip_buf_register_dmabuf,
	.buf_unregister = xnvme_be_upcie_hip_buf_unregister,
	.buf_get_alignment = xnvme_be_upcie_hip_buf_get_alignment,
#else
	.buf_alloc = xnvme_be_nosys_buf_alloc,
	.buf_realloc = xnvme_be_nosys_buf_realloc,
	.buf_free = xnvme_be_nosys_buf_free,
	.buf_vtophys = xnvme_be_nosys_buf_vtophys,
	.buf_register = xnvme_be_nosys_buf_register,
	.buf_unregister = xnvme_be_nosys_buf_unregister,
#endif
};
