// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_HIP_H
#define __INTERNAL_XNVME_BE_UPCIE_HIP_H
#ifdef XNVME_BE_UPCIE_HIP_ENABLED
#include <xnvme_be.h>

#include <xnvme_be_upcie.h>
#include <upcie/upcie_hip.h>

struct xnvme_be_upcie_ctrlr;

struct xnvme_hip_queue {
	void *sq;
	void *cq;
	void *sqdb;
	void *cqdb;
	uint32_t qid;
	uint16_t depth;
	uint16_t tail;
	uint16_t head;
	uint8_t phase;
	uint8_t _rsvd[3];
	uint32_t timeout_ms;
	uint64_t ticks_per_ms;
};

struct xnvme_be_upcie_hip_ctrlr {
	struct xnvme_be_upcie_ctrlr *ctrlr; ///< NULL when the slot is free
	uint64_t reg_offset;
};

/**
 * State used across multiple instances of controllers/namespaces
 */
struct xnvme_be_upcie_hip_rte {
	int hip_device; ///< The HIP device ordinal of the heap
	struct hipmem_config hip_config;
	struct hipmem_heap hip_heap;
	struct dmamem dmem; ///< Shared translation; unused where each controller needs its own
	int dmem_is_shared;
	int dmem_in_range;
	struct xnvme_be_upcie_hip_ctrlr ctrlrs[XNVME_BE_CREF_MAX_ENTRIES];

	int is_initialized;
};

extern struct xnvme_be_upcie_hip_rte g_upcie_hip_rte;

extern struct xnvme_be_mem g_xnvme_be_upcie_mem_hip;
extern struct xnvme_be_dev g_xnvme_be_upcie_dev_hip;
extern struct xnvme_be_async g_xnvme_be_upcie_async_hip;

int
xnvme_be_upcie_hip_queue_init(struct xnvme_queue *queue, int opts);

int
xnvme_be_upcie_hip_queue_term(struct xnvme_queue *queue);

/**
 * Switch the calling thread to the HIP device of the heap
 *
 * @return 0 on success with the previous device in 'prev', -EIO when HIP fails
 */
int
xnvme_be_upcie_hip_device_enter(int *prev);

/** Switch the calling thread back to the device xnvme_be_upcie_hip_device_enter() left */
void
xnvme_be_upcie_hip_device_leave(int prev);

/**
 * Stop the relay of the GPU-issued queues of a controller about to be closed, detach the queues
 * from it, and release its doorbells' mappings for the GPU; the queues' memory goes with the
 * runtime
 */
void
xnvme_be_upcie_hip_gpu_ctrlr_term(struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Reserve the address of each doorbell page still registered with HIP after the controller's
 * BAR0 mapping is gone, so nothing else is mapped there before the unregistering
 */
void
xnvme_be_upcie_hip_gpu_ctrlr_unmapped(void);

/** Release what the GPU-issued queues keep across controllers; after the CQ mirror has stopped */
void
xnvme_be_upcie_hip_gpu_term(void);

#endif /* XNVME_BE_UPCIE_HIP_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_HIP_H */
