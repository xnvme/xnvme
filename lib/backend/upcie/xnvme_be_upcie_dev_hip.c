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
	if (slot->qpool_reg_offset) {
		xnvme_be_upcie_cplane_unregister_client_mem(slot->ctrlr, slot->qpool_reg_offset);
	}
	if (slot->cqpool_reg_offset) {
		xnvme_be_upcie_cplane_unregister_client_mem(slot->ctrlr, slot->cqpool_reg_offset);
	}

	memset(slot, 0, sizeof(*slot));
}

static int
_hip_heap_init(size_t heap_size)
{
	int err;

	err = hipmem_heap_init(&g_upcie_hip_rte.hip_heap, heap_size, &g_upcie_hip_rte.hip_config);
	if (err) {
		return err;
	}
	err = xnvme_buf_reg_add_xfer(&g_upcie_hip_rte.hip_heap,
				     (void *)(uintptr_t)g_upcie_hip_rte.hip_heap.vaddr,
				     g_upcie_hip_rte.hip_heap.size, 0, XNVME_BUF_XFER_HIP);
	if (err) {
		hipmem_heap_term(&g_upcie_hip_rte.hip_heap);
	}

	return err;
}

static void
_hip_heap_term(void)
{
	struct xnvme_buf_reg *reg = xnvme_buf_reg_any(&g_upcie_hip_rte.hip_heap);

	if (reg) {
		xnvme_buf_reg_remove(reg);
	}
	hipmem_heap_term(&g_upcie_hip_rte.hip_heap);
}

static void
_hip_rte_term(void)
{
	struct xnvme_buf_reg *reg;

	if (!g_upcie_hip_rte.is_initialized) {
		return;
	}

	xnvme_be_upcie_hip_cqmirror_term();
	/* The last upcie-hip device of each controller deleted its GPU-issued queues when it
	 * closed; the records left are forgotten here, before xnvme_be_upcie_hip_gpu_term(), see
	 * xnvme_be_upcie_hip_gpu_ctrlr_term() for which of them are deleted */
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		if (g_upcie_hip_rte.ctrlrs[i].ctrlr) {
			xnvme_be_upcie_hip_gpu_ctrlr_term(g_upcie_hip_rte.ctrlrs[i].ctrlr);
		}
	}
	xnvme_be_upcie_hip_gpu_term();
	xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, NULL);
	while ((reg = xnvme_buf_reg_any(&g_upcie_hip_rte.dmem))) {
		xnvme_buf_reg_remove(reg);
	}
	dmamem_destroy(&g_upcie_hip_rte.dmem);
	g_upcie_hip_rte.cqpool_dmem = 0;
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		_hip_ctrlr_term(&g_upcie_hip_rte.ctrlrs[i]);
	}
	_hip_heap_term();

	g_upcie_hip_rte.is_initialized = 0;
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

	return 0;
}

static int
_hip_rte_init(size_t heap_size, uint32_t gpu_id, struct xnvme_be_upcie_ctrlr *ctrlr)
{
	int err;

	if (g_upcie_hip_rte.is_initialized) {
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

	err = _hip_heap_init(heap_size);
	if (err) {
		XNVME_DEBUG("FAILED: _hip_heap_init(); err(%d)", err);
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
				DMAMEM_BACKING_DMABUF,
				(uint32_t)g_upcie_hip_rte.hip_config.device_pagesize);
		}
		if (err) {
			XNVME_DEBUG("FAILED: registering the HIP heap with the server; err(%d)",
				    err);
			_hip_ctrlr_term(slot);
			_hip_heap_term();
			return err;
		}
		g_upcie_hip_rte.dmem_is_shared = 1;
	} else if (!xnvme_be_upcie_iova_range_required()) {
		err = dmamem_from_hip_registry(&g_upcie_hip_rte.dmem, &g_upcie_hip_rte.hip_heap,
					       xnvme_be_upcie_va_bits());
		if (err) {
			XNVME_DEBUG("FAILED: dmamem_from_hip_registry(); err(%d)", err);
			_hip_heap_term();
			return err;
		}
		g_upcie_hip_rte.dmem_is_shared = 1;
	} else if (g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		err = dmamem_from_hip_iommufd(&g_upcie_hip_rte.dmem, &g_upcie_hip_rte.hip_heap,
					      &g_upcie_rte.aspace.iommufd);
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
 * upcie-hip device is opened.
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
		struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
		struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);

		XNVME_DEBUG("FAILED: _hip_dev_dmem_init(); err(%d)", err);
		if (!atomic_load(&g_hip_ctrlr_count)) {
			_hip_rte_term();
		} else if (slot && !slot->ndevs) {
			/* As xnvme_be_upcie_hip_dev_close() does for the last device of a
			 * controller */
			xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, state->ctrlr);
			_hip_ctrlr_term(slot);
		}
		return err;
	}

	{
		struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
		struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);

		if (slot) {
			++slot->ndevs;
		}
	}
	atomic_fetch_add(&g_hip_ctrlr_count, 1);
	return 0;
}

static int
xnvme_be_upcie_hip_ctrlr_term(void *handle)
{
	xnvme_be_upcie_hip_gpu_ctrlr_term(handle);
	xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, handle);
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		if (g_upcie_hip_rte.ctrlrs[i].ctrlr == handle) {
			_hip_ctrlr_term(&g_upcie_hip_rte.ctrlrs[i]);
		}
	}

	return xnvme_be_upcie_ctrlr_term(handle);
}

static void
xnvme_be_upcie_hip_dev_close(struct xnvme_dev *dev)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(dev)->upcie_state;
	struct xnvme_be_upcie_hip_ctrlr *slot = _hip_ctrlr_slot_of(state->ctrlr);

	/* xnvme_be_upcie_hip_ctrlr_term() runs only for a controller that upcie-hip opened, so the
	 * slot is cleared here; a controller allocated later at the same address would otherwise
	 * match the slot, and take its doorbells */
	if (slot && !--slot->ndevs) {
		xnvme_be_upcie_hip_gpu_dev_term(dev);
		xnvme_be_upcie_served_mem_unmap_all(&g_upcie_hip_rte.dmem, state->ctrlr);
		_hip_ctrlr_term(slot);
	}
	_hip_dev_dmem_term(dev);

	if (atomic_fetch_sub(&g_hip_ctrlr_count, 1) == 1) {
		_hip_rte_term();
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
	.ctrlr_term = xnvme_be_upcie_hip_ctrlr_term,
#else
	.dev_open = xnvme_be_nosys_dev_open,
	.dev_close = xnvme_be_nosys_dev_close,
#endif
};
