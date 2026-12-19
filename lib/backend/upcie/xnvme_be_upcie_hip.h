// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_HIP_H
#define __INTERNAL_XNVME_BE_UPCIE_HIP_H
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <xnvme_be.h>

#include <xnvme_be_upcie.h>
#include <upcie/upcie_hip.h>
#include <upcie/nvme/nvme_qpair_cuda.h>

struct xnvme_be_upcie_ctrlr;

struct xnvme_be_upcie_hip_ctrlr {
	struct xnvme_be_upcie_ctrlr *ctrlr; ///< NULL when the slot is free
	uint64_t reg_offset;
	void *db_bar0;     ///< BAR0 as the host maps it; NULL until a GPU-issued queue needs it
	void *db_dev;      ///< The doorbell page of BAR0 as a HIP kernel addresses it
	int db_registered; ///< Whether the doorbell page is ours to hipHostUnregister()
	uint64_t qpool_reg_offset;  ///< Served: the pool of the GPU-issued queues, registered once
	uint64_t cqpool_reg_offset; ///< Served: the pool of the mirrored CQs, registered once
};

/**
 * GPU-resident NVMe queue pair, host definition; lives in device memory, so do not
 * dereference it here. Mirrored for hipcc in `libxnvme_hip.h`.
 */
struct xnvme_hip_queue {
	struct nvme_qpair_cuda qpair;
};

/**
 * State used across multiple instances of controllers/namespaces
 */
struct xnvme_be_upcie_hip_rte {
	struct hipmem_config hip_config;
	struct hipmem_heap hip_heap;
	struct dmamem dmem; ///< Shared translation; unused where each controller needs its own
	int dmem_is_shared;
	int dmem_in_range;
	struct xnvme_be_upcie_hip_ctrlr ctrlrs[XNVME_BE_CREF_MAX_ENTRIES];
	int gpu_id;      ///< The GPU the heap and the GPU-issued queues are on
	int cqpool_dmem; ///< Whether the pool of the mirrored CQs is mapped in dmem

	int is_initialized;
};

extern struct xnvme_be_upcie_hip_rte g_upcie_hip_rte;

/** The number of GPU-issued queues open; changed under xnvme_lock() */
int
xnvme_be_upcie_hip_gpu_nqueues(void);

/**
 * Forget the GPU-issued queues of 'ctrlr', also those not destroyed. With a server they are
 * deleted first, and one whose delete fails keeps its region until xnvme_be_upcie_hip_gpu_term().
 * Without one they are not deleted: resetting the controller ends them, and they stay created
 * while an upcie device keeps the controller open
 */
void
xnvme_be_upcie_hip_gpu_ctrlr_term(struct xnvme_be_upcie_ctrlr *ctrlr);

/** Forget the GPU-issued queues left open, and free the memory they lie in */
void
xnvme_be_upcie_hip_gpu_term(void);

/** Queues are created Physically Contiguous, so their IOVAs are checked rather than assumed */
static inline int
xnvme_be_upcie_hip_iova_contiguous(struct dmamem *dmem, void *va, size_t nbytes)
{
	uint64_t base = dmamem_va_to_iova(dmem, va);

	if (!base) {
		return 0;
	}
	for (size_t off = 4096; off < nbytes; off += 4096) {
		if (dmamem_va_to_iova(dmem, (uint8_t *)va + off) != base + off) {
			return 0;
		}
	}

	return 1;
}

static inline struct xnvme_be_upcie_hip_ctrlr *
_hip_ctrlr_slot_of(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	for (int i = 0; i < XNVME_BE_CREF_MAX_ENTRIES; ++i) {
		if (g_upcie_hip_rte.ctrlrs[i].ctrlr == ctrlr) {
			return &g_upcie_hip_rte.ctrlrs[i];
		}
	}

	return NULL;
}

extern struct xnvme_be_mem g_xnvme_be_upcie_mem_hip;
extern struct xnvme_be_dev g_xnvme_be_upcie_dev_hip;
extern struct xnvme_be_async g_xnvme_be_upcie_async_hip;

int
xnvme_be_upcie_hip_queue_init(struct xnvme_queue *queue, int opts);

int
xnvme_be_upcie_hip_queue_term(struct xnvme_queue *queue);

#endif /* XNVME_BE_UPCIE_HIP_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_HIP_H */
