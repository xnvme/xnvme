// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * GPU NVMe IO helpers for HIP/ROCm
 *
 * HIP counterpart of `libxnvme_cuda.h`: host-side queue management and device-side
 * helpers for submitting NVMe commands from HIP kernels.
 *
 * @note This API is experimental and may change without notice.
 *
 * @file libxnvme_hip.h
 */

#ifndef __LIBXNVME_HIP_H
#define __LIBXNVME_HIP_H

#include <stdint.h>

#ifdef __HIPCC__
#include <errno.h>

/**
 * GPU-resident NVMe queue pair, in HIP device memory; create via xnvme_hip_queue_create()
 *
 * Must stay byte-identical to `struct nvme_qpair_cuda`, which the host half fills.
 */
struct xnvme_hip_queue {
	void *sq;         ///< VA-Pointer to DMA-capable memory backing the Submission Queue (SQ)
	void *cq;         ///< VA-Pointer to DMA-capable memory backing the Completion Queue (CQ)
	void *sqdb;       ///< Pointer to Submission Queue Doorbell Register in bar0
	void *cqdb;       ///< Pointer to Completion Queue Doorbell Register in bar0
	uint32_t qid;     ///< The admin: queue-id == 0 ; io: queue-id > 0;
	uint16_t depth;   ///< Length of the queue-pair
	uint16_t tail;    ///< Submission Queue Tail Pointer
	uint16_t head;    ///< Completion Queue Head Pointer
	uint8_t phase;    ///< Expected CQ phase bit; flips each time the CQ head wraps to 0
	uint8_t _rsvd[3]; ///< Padding to align timeout_ms to a 4-byte boundary
	uint32_t timeout_ms;    ///< Command timeout in milliseconds (derived from cap.to)
	uint64_t clocks_per_ms; ///< Cycles per ms of xnvme_hip_gpu_clock() (WallClockRate)
};
#else
struct xnvme_hip_queue;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create a GPU-resident NVMe IO queue; the result can be passed as a kernel argument
 *
 * With ``XNVME_QUEUE_SQ_HOSTMEM`` in ``opts`` it fails with -ENOTSUP; the other queue options
 * are ignored.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev   An xnvme_dev opened on an ``upcie-hip`` device
 * @param depth Number of IO slots in the queue
 * @param opts  Queue options, see ::xnvme_queue_opts; 0 for the defaults
 * @param queue On success, set to a device pointer to the GPU queue
 *
 * @return 0 on success, -ENOTCONN when no ``upcie-hip`` device is open, another
 * negative error code on failure
 */
int
xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
		       struct xnvme_hip_queue **queue);

/**
 * Delete a GPU-resident NVMe IO queue from the controller and free it
 *
 * Destroy it before closing the device that created it.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev   The xnvme_dev used to create the queue
 * @param queue GPU queue pointer returned by xnvme_hip_queue_create()
 */
void
xnvme_hip_queue_destroy(struct xnvme_dev *dev, struct xnvme_hip_queue *queue);

#ifdef __HIPCC__

/**
 * Fixed-frequency counter for the reap deadline, in `clocks_per_ms` units
 *
 * Not clock64(): on amdgcn that is the shader clock, which moves with the DPM state.
 */
static inline __device__ uint64_t
xnvme_hip_gpu_clock(void)
{
	return wall_clock64();
}

/**
 * Write a command into the SQ at `offset` from the tail
 */
static inline __device__ void
xnvme_hip_enqueue_at_i(struct xnvme_hip_queue *qp, union xnvme_spec_sqe *cmd, uint16_t offset)
{
	union xnvme_spec_sqe *sq = (union xnvme_spec_sqe *)qp->sq;
	uint16_t index           = (qp->tail + offset) % qp->depth;

	// Volatile destination so every word is actually stored
	uint32_t *src          = (uint32_t *)cmd;
	volatile uint32_t *dst = (volatile uint32_t *)&sq[index];

	for (unsigned i = 0; i < sizeof(union xnvme_spec_sqe) / sizeof(uint32_t); i++) {
		dst[i] = src[i];
	}
}

/**
 * Advance the SQ tail by `increment` and ring the SQ doorbell
 */
static inline __device__ void
xnvme_hip_sq_update(struct xnvme_hip_queue *qp, uint16_t increment)
{
	qp->tail = (qp->tail + increment) % qp->depth;

	// Write the SQEs back to VRAM before the doorbell, or the controller DMAs stale bytes
	__threadfence_system();

	*(volatile uint32_t *)qp->sqdb = qp->tail;
}

/**
 * Load one 32-bit CQ word written by the controller
 *
 * The CQ is in VRAM: acquire at system scope is what emits the L2 invalidate on gfx90a.
 * Do not weaken to relaxed; the poll would spin on a stale line until timeout.
 */
static inline __device__ uint32_t
xnvme_hip_load_dev32(const volatile uint32_t *addr)
{
	return __hip_atomic_load((const uint32_t *)addr, __ATOMIC_ACQUIRE,
				 __HIP_MEMORY_SCOPE_SYSTEM);
}

/**
 * Reap the CQE at `offset` from the head, waiting up to `timeout_ms`
 *
 * Does **not** advance the head or ring the doorbell. Returns 0 or -EAGAIN on timeout.
 */
static inline __device__ int
xnvme_hip_reap_at_i(struct xnvme_hip_queue *qp, int timeout_ms, struct xnvme_spec_cqe *cpl,
		    uint16_t offset)
{
	volatile struct xnvme_spec_cqe *cq  = (volatile struct xnvme_spec_cqe *)qp->cq;
	uint16_t index                      = (qp->head + offset) % qp->depth;
	volatile struct xnvme_spec_cqe *cqe = &cq[index];
	// Past the wrap point the controller has already flipped the phase tag
	uint8_t expected_phase =
		((uint16_t)(qp->head + offset) >= qp->depth) ? (qp->phase ^ 1) : qp->phase;

	// Dword 3 holds cid (low) and status (high, phase in bit 0): one read, no tearing
	const volatile uint32_t *dw3 = &((const volatile uint32_t *)cqe)[3];

	int64_t deadline =
		(int64_t)xnvme_hip_gpu_clock() + (int64_t)timeout_ms * (int64_t)qp->clocks_per_ms;

	do {
		uint32_t dw     = xnvme_hip_load_dev32(dw3);
		uint16_t cid    = (uint16_t)(dw & 0xFFFF);
		uint16_t status = (uint16_t)(dw >> 16);

		if ((cid < 0xFFFF) && ((status & 0x1) == expected_phase)) {
			*cpl = *(struct xnvme_spec_cqe *)cqe;
			return 0;
		}
	} while ((int64_t)xnvme_hip_gpu_clock() < deadline);

	return -EAGAIN;
}

/**
 * Advance the CQ head by `increment`, flipping the phase on wrap, and ring the CQ doorbell
 */
static inline __device__ void
xnvme_hip_cq_update(struct xnvme_hip_queue *qp, uint16_t increment)
{
	uint16_t new_head = qp->head + increment;

	if (new_head >= qp->depth) {
		new_head -= qp->depth;
		qp->phase ^= 1;
	}
	qp->head                       = new_head;
	*(volatile uint32_t *)qp->cqdb = qp->head;
}

/**
 * Submit one command per thread and reap its completion; one block per queue
 *
 * All threads of the block must call it (it contains barriers); threads with
 * tid >= batch_size only join them. Returns 0, -EAGAIN on timeout, or the NVMe status.
 */
static inline __device__ int
xnvme_hip_cmd_io(struct xnvme_hip_queue *qp, union xnvme_spec_sqe *cmd, size_t tid,
		 size_t batch_size)
{
	struct xnvme_spec_cqe cpl = {};
	int err                   = 0;

	if (tid < batch_size) {
		cmd->common.cid = tid;
		xnvme_hip_enqueue_at_i(qp, cmd, tid);
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_hip_sq_update(qp, batch_size);
	}

	if (tid < batch_size) {
		err = xnvme_hip_reap_at_i(qp, qp->timeout_ms, &cpl, tid);
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_hip_cq_update(qp, batch_size);
	}

	if (err) {
		return err;
	}

	return (cpl.status & XNVME_SPEC_CQE_STATUS_SC) >> 1;
}

#endif /* __HIPCC__ */

#ifdef __cplusplus
}
#endif

#endif /* __LIBXNVME_HIP_H */
