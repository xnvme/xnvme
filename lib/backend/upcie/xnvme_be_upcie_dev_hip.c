// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <stdatomic.h>
#include <stdlib.h>
#include <xnvme_dev.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_hip.h>
#include <xnvme_be_upcie_hip_cqmirror.h>
#include <xnvme_be_state.h>
#include <xnvme_buf.h>

static _Atomic int g_hip_ctrlr_count;

static void
_hip_ctrlr_term(struct xnvme_be_upcie_hip_ctrlr *slot)
{
	if (!slot->ctrlr) {
		return;
	}
	if (slot->db_registered) {
		hipHostUnregister((char *)slot->db_bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET);
	}
	if (slot->reg_offset) {
		/* Unchecked: a server that has gone reclaims on the socket closing */
		xnvme_be_upcie_cplane_unregister_client_mem(slot->ctrlr, slot->reg_offset);
	}

	memset(slot, 0, sizeof(*slot));
}

void
xnvme_be_upcie_hip_rte_term(void)
{
	struct xnvme_buf_reg *reg;
	int prev;

	if (!g_upcie_hip_rte.is_initialized) {
		return;
	}
	if (g_upcie_rte.mem.pinned) {
		/* A controller may still write into the device heap and into the
		 * mirrored CQs too, see _rte_pin(); they stay along with the host
		 * heap */
		return;
	}

	/* The last controller may be closed by a thread on another device */
	if (hipGetDevice(&prev) != hipSuccess) {
		prev = g_upcie_hip_rte.gpu_id;
	}
	if (prev != g_upcie_hip_rte.gpu_id) {
		hipSetDevice(g_upcie_hip_rte.gpu_id);
	}

	xnvme_be_upcie_hip_cqmirror_term();
	xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, NULL);
	while ((reg = xnvme_buf_reg_any(&g_upcie_hip_rte.dmem))) {
		xnvme_buf_reg_remove(reg);
	}
	dmamem_destroy(&g_upcie_hip_rte.dmem);
	g_upcie_hip_rte.dmem_is_shared = 0;
	g_upcie_hip_rte.dmem_in_range = 0;
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		_hip_ctrlr_term(&g_upcie_hip_rte.ctrlrs[i]);
	}
	hipmem_heap_term(&g_upcie_hip_rte.hip_heap);

	if (prev != g_upcie_hip_rte.gpu_id) {
		hipSetDevice(prev);
	}

	g_upcie_hip_rte.is_initialized = 0;
}

void
xnvme_be_upcie_hip_ctrlr_release(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct xnvme_be_upcie_hip_ctrlr *slot;

	if (!g_upcie_hip_rte.is_initialized) {
		return;
	}

	xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, ctrlr);
	slot = _hip_ctrlr_slot_of(ctrlr);
	if (slot) {
		_hip_ctrlr_term(slot);
	}
}

static struct xnvme_be_upcie_hip_ctrlr *
_hip_ctrlr_slot(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct xnvme_be_upcie_hip_ctrlr *free_slot = NULL;

	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		struct xnvme_be_upcie_hip_ctrlr *slot = &g_upcie_hip_rte.ctrlrs[i];

		if (slot->ctrlr == ctrlr) {
			return slot;
		}
		if (!free_slot && !slot->ctrlr) {
			free_slot = slot;
		}
	}

	return free_slot;
}

/* Served, whether the heap is registered through a controller other than the one of 'slot' */
static int
_hip_ctrlr_registered_other(const struct xnvme_be_upcie_hip_ctrlr *slot)
{
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		const struct xnvme_be_upcie_hip_ctrlr *other = &g_upcie_hip_rte.ctrlrs[i];

		if ((other != slot) && other->ctrlr && other->reg_offset) {
			return 1;
		}
	}

	return 0;
}

static int
_hip_ctrlr_init(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot(ctrlr);
	const struct hostmem_shared_desc *desc = NULL;
	int err;

	if (!slot) {
		XNVME_DEBUG("FAILED: more than %d controllers on one GPU runtime",
			    XNVME_BE_CREF_MAX_ENTRIES);
		return -ENOSPC;
	}
	if (slot->ctrlr) {
		return 0;
	}
	slot->ctrlr = ctrlr;

	if (!g_upcie_rte.connection.alive) {
		return 0;
	}

	err = xnvme_be_upcie_cplane_register_client_mem(
		ctrlr, g_upcie_hip_rte.hip_heap.dmabuf.fd, g_upcie_hip_rte.hip_heap.size,
		(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize, &desc, &slot->reg_offset);
	if (err) {
		XNVME_DEBUG("FAILED: registering the HIP heap for the controller; err(%d)", err);
		memset(slot, 0, sizeof(*slot));
		return err;
	}

	/* With no other registration left the server let go of the heap and may
	 * have placed it elsewhere, so translate by what it says now */
	if (!_hip_ctrlr_registered_other(slot)) {
		dmamem_destroy(&g_upcie_hip_rte.dmem);
		err = xnvme_be_upcie_dmem_from_desc(
			&g_upcie_hip_rte.dmem, (void *)(uintptr_t)g_upcie_hip_rte.hip_heap.vaddr,
			desc, DMAMEM_BACKING_HIPMEM,
			(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_dmem_from_desc(); err(%d)", err);
			_hip_ctrlr_term(slot);
			return err;
		}
	}

	return 0;
}

static int
_hip_rte_init(size_t heap_size, uint32_t gpu_id, struct xnvme_be_upcie_ctrlr *ctrlr)
{
	int err;

	if (g_upcie_hip_rte.is_initialized) {
		if ((int)gpu_id != g_upcie_hip_rte.gpu_id) {
			XNVME_DEBUG("FAILED: gpu_id(%u); the runtime is on gpu_id(%d)", gpu_id,
				    g_upcie_hip_rte.gpu_id);
			return -EINVAL;
		}
		return _hip_ctrlr_init(ctrlr);
	}

	if (!heap_size) {
		heap_size = XNVME_BE_UPCIE_DEFAULT_HEAP_SIZE;
	}

	err = hipInit(0);
	if (err) {
		XNVME_DEBUG("FAILED: hipInit(); err(%d)", err);
		return -ENODEV;
	}

	err = hipSetDevice(gpu_id);
	if (err) {
		XNVME_DEBUG("FAILED: hipSetDevice(); err(%d)", err);
		return -ENODEV;
	}
	g_upcie_hip_rte.gpu_id = (int)gpu_id;

	err = hipmem_config_init(&g_upcie_hip_rte.hip_config, gpu_id);
	if (err) {
		XNVME_DEBUG("FAILED: hipmem_config_init(); err(%d)", err);
		return err;
	}

	// AMD's dma-buf export (hipMemGetHandleForAddressRange) requires the VRAM
	// range to be 2 MiB aligned/sized; rounding only to device_pagesize (4 KiB)
	// makes hipmem_heap_init() fail with -EINVAL on ROCm.
	const size_t dmabuf_gran = 2UL << 20;
	heap_size = ((heap_size + dmabuf_gran - 1) / dmabuf_gran) * dmabuf_gran;

	err = hipmem_heap_init(&g_upcie_hip_rte.hip_heap, heap_size, &g_upcie_hip_rte.hip_config);
	if (err) {
		XNVME_DEBUG("FAILED: hipmem_heap_init(); err(%d)", err);
		return err;
	}

	if (g_upcie_rte.connection.alive) {
		struct xnvme_be_upcie_hip_ctrlr *slot = &g_upcie_hip_rte.ctrlrs[0];
		const struct hostmem_shared_desc *desc = NULL;

		slot->ctrlr = ctrlr;
		err = xnvme_be_upcie_cplane_register_client_mem(
			ctrlr, g_upcie_hip_rte.hip_heap.dmabuf.fd, g_upcie_hip_rte.hip_heap.size,
			(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize, &desc,
			&slot->reg_offset);
		if (!err) {
			err = xnvme_be_upcie_dmem_from_desc(
				&g_upcie_hip_rte.dmem,
				(void *)(uintptr_t)g_upcie_hip_rte.hip_heap.vaddr, desc,
				DMAMEM_BACKING_HIPMEM,
				(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize);
		}
		if (err) {
			XNVME_DEBUG("FAILED: registering the HIP heap with the server; err(%d)",
				    err);
			_hip_ctrlr_term(slot);
			hipmem_heap_term(&g_upcie_hip_rte.hip_heap);
			return err;
		}
		g_upcie_hip_rte.dmem_is_shared = 1;
	} else if (!xnvme_be_upcie_iova_range_required()) {
		err = dmamem_from_hip_registry(&g_upcie_hip_rte.dmem, &g_upcie_hip_rte.hip_heap,
					       xnvme_be_upcie_va_bits());
		if (err) {
			XNVME_DEBUG("FAILED: dmamem_from_hip_registry(); err(%d)", err);
			hipmem_heap_term(&g_upcie_hip_rte.hip_heap);
			return err;
		}
		g_upcie_hip_rte.dmem_is_shared = 1;
	} else if (g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		err = dmamem_from_hip_iommufd(&g_upcie_hip_rte.dmem, &g_upcie_hip_rte.hip_heap,
					      &g_upcie_rte.cdev.iommufd);
		if (err) {
			XNVME_DEBUG("FAILED: dmamem_from_hip_iommufd(); err(%d); mapping per "
				    "controller instead",
				    err);
		} else {
			g_upcie_hip_rte.dmem_is_shared = 1;
		}
	}

	g_upcie_hip_rte.is_initialized = 1;
	g_upcie_hip_rte.ctrlrs[0].ctrlr = ctrlr;

	return 0;
}

static int
_hip_dev_dmem_init(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	int err;

	if (g_upcie_hip_rte.dmem_is_shared && !g_upcie_hip_rte.dmem_in_range) {
		state->dmem = &g_upcie_hip_rte.dmem;
		return 0;
	}

	err = xnvme_be_upcie_iova_range_open(&state->range, dev->ident.uri);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_iova_range_open(%s); err(%d)", dev->ident.uri,
			    err);
		return err;
	}

	if (!g_upcie_hip_rte.dmem_is_shared) {
		err = dmamem_from_hip_iommu_map_pa(&g_upcie_hip_rte.dmem,
						   &g_upcie_hip_rte.hip_heap,
						   xnvme_be_upcie_va_bits(), state->range.imp);
		if (err) {
			XNVME_DEBUG("FAILED: dmamem_from_hip_iommu_map_pa(); err(%d)", err);
			xnvme_be_upcie_iova_range_close(&state->range);
			return err;
		}
		g_upcie_hip_rte.dmem_is_shared = 1;
		g_upcie_hip_rte.dmem_in_range = 1;
	}

	state->dmem = &g_upcie_hip_rte.dmem;

	return 0;
}

static void
_hip_dev_dmem_term(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_buf_reg *reg;

	state->dmem = NULL;

	if (!state->range.alive) {
		return;
	}

	/* The mappings go with the range, so the table goes with the last hold */
	if (atomic_load(&g_hip_ctrlr_count) == 1) {
		while ((reg = xnvme_buf_reg_any(&g_upcie_hip_rte.dmem))) {
			xnvme_buf_reg_remove(reg);
		}
		dmamem_destroy(&g_upcie_hip_rte.dmem);
		g_upcie_hip_rte.dmem_is_shared = 0;
		g_upcie_hip_rte.dmem_in_range = 0;
	}
	xnvme_be_upcie_iova_range_close(&state->range);
}

/**
 * Open a uPCIe HIP device handle.
 *
 * Memory layout
 * -------------
 * This backend uses a hybrid memory model for PCIe P2P DMA:
 *
 *  - NVMe control structures (SQ, CQ, PRP lists) are allocated from the host
 *    hugepage heap (g_upcie_rte).  The CPU writes these structures and the
 *    NVMe controller reads them; host hugepages are required because the
 *    controller cannot DMA-read GPU DRAM through BAR1 for the control path.
 *
 *  - Data buffers (xnvme_buf_alloc) are allocated from the HIP device heap
 *    (g_upcie_hip_rte).  The NVMe controller accesses these directly via
 *    PCIe P2P DMA, bypassing host DRAM entirely.
 *
 * Consequently, both the host hugepage runtime and the HIP device heap are
 * initialized from the deploy's host_heap_size/device_heap_size when the first
 * upcie-hip device is opened. Both are released when the last upcie controller
 * of the process closes, whichever upcie variant opened it; a HIP runtime still
 * up when another upcie-hip device is opened is used as it is, with its heap
 * size, and an open with another gpu_id fails with -EINVAL. Once the host heap
 * is pinned the base dev_open refuses, before a runtime is brought up.
 */
static int
xnvme_be_upcie_hip_dev_open(struct xnvme_dev *dev)
{
	int err;

	err = xnvme_be_upcie_dev_open(dev);
	if (err) {
		return err;
	}

	{
		struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;

		err = _hip_rte_init(dev->opts.device_heap_size, dev->opts.gpu_id, state->ctrlr);
	}
	if (err) {
		XNVME_DEBUG("FAILED: _hip_rte_init(); err(%d)", err);
		return err;
	}

	/* Data buffers live in device memory for this backend; the control path
	 * (queues, PRP lists) stays on the host heap set by the base dev_open. */
	err = _hip_dev_dmem_init(dev);
	if (err) {
		XNVME_DEBUG("FAILED: _hip_dev_dmem_init(); err(%d)", err);
		return err;
	}

	atomic_fetch_add(&g_hip_ctrlr_count, 1);
	return 0;
}

/**
 * The registrations made with xnvme_buf_register() go with the last device, as there is no
 * device left to unregister them through. The device heap is not released here but with the
 * last controller, by _rte_term(): the controller this device was on may still write into it,
 * and its close, which says so, comes after this.
 */
static void
xnvme_be_upcie_hip_dev_close(struct xnvme_dev *dev)
{
	struct xnvme_buf_reg *reg;

	_hip_dev_dmem_term(dev);

	if (atomic_fetch_sub(&g_hip_ctrlr_count, 1) == 1) {
		xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, NULL);
		while ((reg = xnvme_buf_reg_any(&g_upcie_hip_rte.dmem))) {
			/* Served, the range is forgotten even when the server keeps it */
			if (!g_upcie_rte.connection.alive) {
				xnvme_be_upcie_dmamem_unmap(&g_upcie_hip_rte.dmem, reg->vaddr);
			}
			xnvme_buf_reg_remove(reg);
		}
	}
	xnvme_be_upcie_dev_close(dev);
}

#endif

struct xnvme_be_dev g_xnvme_be_upcie_dev_hip = {
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
	.dev_open = xnvme_be_upcie_hip_dev_open,
	.dev_close = xnvme_be_upcie_hip_dev_close,
	.id = "upcie-hip",
	.ctrlr_init = xnvme_be_upcie_ctrlr_init,
	.ctrlr_term = xnvme_be_upcie_ctrlr_term,
#else
	.dev_open = xnvme_be_nosys_dev_open,
	.dev_close = xnvme_be_nosys_dev_close,
#endif
};
