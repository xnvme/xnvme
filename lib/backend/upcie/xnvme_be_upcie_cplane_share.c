// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * What a server hands a client of a controller: the descriptors and the description of
 * the heap the client maps to reach the controller.
 */
#include <errno.h>
#include <string.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_share.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

static int
_xnvme_be_upcie_cplane_share_get(struct xnvme_dev *dev, struct xnvme_be_upcie_cplane_share *out)
{
	struct xnvme_be_upcie_state *state;
	struct hostmem_shared_desc *desc;
	struct nvme_controller *ctrl;
	size_t desc_offset, desc_nbytes, uri_len;
	char *heap_base;
	int err;

	if (!dev || !out) {
		return -EINVAL;
	}

	state = &xnvme_be_state(dev)->upcie_state;
	ctrl = state->ctrlr->ctrl;
	heap_base = g_upcie_rte.mem.dmem->base_va;

	/* Clients rebuild the controller from this name, so it must fit theirs,
	 * and it passes through the control-plane replies on the way */
	XNVME_STATIC_ASSERT(sizeof(ctrl->dev.func.bdf) <=
				    sizeof(((struct nvme_cplane_msg *)0)->u.init_connection.bdf),
			    "the shared name must fit the INIT_CONNECTION reply");
	XNVME_STATIC_ASSERT(sizeof(ctrl->dev.func.bdf) <=
				    sizeof(((struct nvme_cplane_msg *)0)->u.status.bdf),
			    "the shared name must fit the STATUS reply");
	XNVME_STATIC_ASSERT(sizeof(ctrl->dev.func.bdf) <=
				    sizeof(((struct xnvme_be_upcie_ctrlr *)0)->bdf),
			    "the shared name must fit the client's controller");
	uri_len = strlen(dev->ident.uri);
	if (uri_len >= sizeof(ctrl->dev.func.bdf)) {
		XNVME_DEBUG("FAILED: uri(%s) does not fit a bdf", dev->ident.uri);
		return -ENAMETOOLONG;
	}

	if (!g_upcie_rte.mem.heap_alive || !heap_base) {
		XNVME_DEBUG("FAILED: no heap to describe");
		return -ENOTCONN;
	}

	/* A base per granule for physical addresses; the header alone behind an IOMMU */
	desc_nbytes = (g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_UIO_LUT)
			      ? hostmem_shared_desc_nbytes(g_upcie_rte.aspace.mem.hp.nphys)
			      : sizeof(struct hostmem_shared_desc);

	err = dmamem_heap_alloc(&g_upcie_rte.mem.heap, desc_nbytes, &desc_offset);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_alloc(desc); err(%d)", err);
		return err;
	}

	desc = (struct hostmem_shared_desc *)(heap_base + desc_offset);

	if (g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_UIO_LUT) {
		err = hostmem_shared_desc_fill(desc, &g_upcie_rte.aspace.mem.hp);
	} else {
		err = hostmem_shared_desc_fill_arithmetic(desc, g_upcie_rte.mem.dmem->size,
							  g_upcie_rte.mem.dmem->base_iova);
	}
	if (err) {
		XNVME_DEBUG("FAILED: describing the heap; err(%d)", err);
		goto failed;
	}

	memset(out, 0, sizeof(*out));
	/* The dmamem's own descriptor, or the hugepage's where the dmamem wraps one */
	out->heap_fd = (g_upcie_rte.mem.dmem->fd >= 0) ? g_upcie_rte.mem.dmem->fd
						       : g_upcie_rte.aspace.mem.hp.fd;
	out->bar0_fd = ctrl->dev.func.bars[0].fd;
	if (out->bar0_fd < 0) {
		struct vfio_region_info region = {.argsz = sizeof(region)};

		/* Mapped through vfio, whose device descriptor a client maps BAR0 from at offset 0
		 */
		region.index = VFIO_PCI_BAR0_REGION_INDEX;
		if (vfio_device_get_region_info(ctrl->dev.device_fd, &region) < 0) {
			err = -errno;
			XNVME_DEBUG("FAILED: vfio_device_get_region_info(BAR0); err(%d)", err);
			goto failed;
		}
		if (region.offset) {
			XNVME_DEBUG("FAILED: BAR0 at offset(0x%llx) of the device", region.offset);
			err = -ENOTSUP;
			goto failed;
		}
		out->bar0_fd = ctrl->dev.device_fd;
	}
	out->bar0_nbytes = ctrl->dev.func.bars[0].size;
	out->heap_nbytes = g_upcie_rte.mem.dmem->size;
	out->base = ctrl->base;
	out->desc_offset = desc_offset;
	memcpy(out->uri, dev->ident.uri, uri_len + 1);
	out->live = 1;

	return 0;

failed:
	dmamem_heap_free(&g_upcie_rte.mem.heap, desc_offset);

	return err;
}

int
xnvme_be_upcie_cplane_share_get(struct xnvme_dev *dev, struct xnvme_be_upcie_cplane_share *out)
{
	int err;

	xnvme_lock();
	err = _xnvme_be_upcie_cplane_share_get(dev, out);
	xnvme_unlock();

	return err;
}

static void
_xnvme_be_upcie_cplane_share_put(struct xnvme_be_upcie_cplane_share *share)
{
	if (!share) {
		return;
	}

	if (!share->live) {
		return;
	}

	dmamem_heap_free(&g_upcie_rte.mem.heap, share->desc_offset);

	memset(share, 0, sizeof(*share));
}

void
xnvme_be_upcie_cplane_share_put(struct xnvme_be_upcie_cplane_share *share)
{
	xnvme_lock();
	_xnvme_be_upcie_cplane_share_put(share);
	xnvme_unlock();
}

#endif
