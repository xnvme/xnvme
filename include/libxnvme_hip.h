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
	uint64_t clocks_per_ms; ///< Cycles per ms of wall_clock64(); 0 waits without timeout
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
 * The queues are in GPU memory. With ``XNVME_QUEUE_SQ_HOSTMEM`` in ``opts``, the Submission
 * Queue is in host memory and the GPU writes the commands across PCIe; the Completion Queue
 * stays in GPU memory. The other queue options are ignored.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev   An xnvme_dev opened on an ``upcie-hip`` device
 * @param depth Number of IO slots in the queue, at most 63, or 255 with
 *              ``XNVME_QUEUE_SQ_HOSTMEM``, as each queue in GPU memory must fit a GPU page of
 *              4 KiB, else -ERANGE
 * @param opts  Queue options, see ::xnvme_queue_opts; 0 for the defaults
 * @param queue On success, set to a device pointer to the GPU queue
 *
 * @return 0 on success, -ENOTCONN when no ``upcie-hip`` device is open, -ENOTSUP where the GPU
 * driver does not register the doorbell page of BAR0 or for a controller opened with
 * xnvme_opts.homi_owner, -EBUSY while a queue with
 * ``XNVME_QUEUE_P2P_CQ_MIRROR`` is open, -ENOSPC when the process holds 64 queues, -EINVAL for
 * a depth of 0 or above 2047, -ERANGE for a depth above the limit of a queue in GPU memory,
 * another negative error code on failure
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
 * 'val' with the bits under 'mask' set to 'bits', as xnvme_bits_set() does, in device code
 */
static inline __device__ uint64_t
xnvme_hip_bits_set(uint64_t val, uint64_t mask, uint64_t bits)
{
	return (val & ~mask) | ((bits * (mask & (~mask + 1))) & mask);
}

/**
 * Write a command into the SQ at `offset` from the tail
 */
static inline __device__ void
xnvme_hip_enqueue_at_i(struct xnvme_hip_queue *qp, union xnvme_cmd_sqe *cmd, uint16_t offset)
{
	union xnvme_cmd_sqe *sq = (union xnvme_cmd_sqe *)qp->sq;
	uint16_t index          = (qp->tail + offset) % qp->depth;

	// Volatile destination so every word is actually stored
	uint32_t *src          = (uint32_t *)cmd;
	volatile uint32_t *dst = (volatile uint32_t *)&sq[index];

	for (unsigned i = 0; i < sizeof(union xnvme_cmd_sqe) / sizeof(uint32_t); i++) {
		dst[i] = src[i];
	}
}

/**
 * Advance the SQ tail by `increment` and ring the SQ doorbell
 *
 * The SQEs this thread wrote with xnvme_hip_enqueue_at_i() reach the controller before the
 * doorbell. A thread that wrote an SQE for another thread to ring calls __threadfence_system()
 * after its write, and before the barrier the two threads share.
 */
static inline __device__ void
xnvme_hip_sq_update(struct xnvme_hip_queue *qp, uint16_t increment)
{
	qp->tail = (qp->tail + increment) % qp->depth;

	// Write this thread's SQEs back before the doorbell, or the controller DMAs stale bytes
	__threadfence_system();

	*(volatile uint32_t *)qp->sqdb = qp->tail;
}

/**
 * Reap the CQE at `offset` from the head, waiting up to `timeout_ms`
 *
 * Does **not** advance the head or ring the doorbell. Returns 0 or -EAGAIN on timeout. Waits
 * without timeout on a GPU that reports no wall clock rate.
 */
static inline __device__ int
xnvme_hip_reap_at_i(struct xnvme_hip_queue *qp, int timeout_ms,
		    struct xnvme_spec_base_completion_queue_entry *cpl, uint16_t offset)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cq =
		(volatile struct xnvme_spec_base_completion_queue_entry *)qp->cq;
	uint16_t index = (qp->head + offset) % qp->depth;
	volatile struct xnvme_spec_base_completion_queue_entry *cqe = &cq[index];
	// Past the wrap point the controller has already flipped the phase tag
	uint8_t expected_phase =
		((uint16_t)(qp->head + offset) >= qp->depth) ? (qp->phase ^ 1) : qp->phase;

	// Dword 3 holds cid (low) and status (high, phase in bit 0): one read, no tearing
	const volatile uint32_t *dw3 = &((const volatile uint32_t *)cqe)[3];

	// Not clock64(): on amdgcn that is the shader clock, which moves with the DPM state
	int64_t deadline =
		(int64_t)wall_clock64() + (int64_t)timeout_ms * (int64_t)qp->clocks_per_ms;

	do {
		// Acquire at system scope emits the L2 invalidate on gfx90a; relaxed would spin on
		// a stale line until timeout
		uint32_t dw     = __hip_atomic_load((const uint32_t *)dw3, __ATOMIC_ACQUIRE,
						    __HIP_MEMORY_SCOPE_SYSTEM);
		uint16_t cid    = (uint16_t)(dw & 0xFFFF);
		uint16_t status = (uint16_t)(dw >> 16);

		if ((cid < 0xFFFF) && ((status & 0x1) == expected_phase)) {
			*cpl = *(struct xnvme_spec_base_completion_queue_entry *)cqe;
			return 0;
		}
	} while (!qp->clocks_per_ms || ((int64_t)wall_clock64() < deadline));

	return -EAGAIN;
}

/**
 * Find the completion of command `cid` among the `n` entries from the head, waiting up to
 * `timeout_ms`
 *
 * Waits for each of the `n` entries in turn to be posted, since the controller posts them in the
 * order it completes the commands and not in the order of submission, and copies the one
 * completing `cid` to `cpl`. The wait for all of them together is bounded by `timeout_ms`, and
 * unbounded on a GPU that reports no wall clock rate. Does **not** advance the head or ring the
 * doorbell.
 *
 * Returns 0, -EAGAIN on timeout, or -ENOENT when none of the `n` entries completes `cid`.
 */
static inline __device__ int
xnvme_hip_reap_cid(struct xnvme_hip_queue *qp, int timeout_ms,
		   struct xnvme_spec_base_completion_queue_entry *cpl, uint16_t cid, uint16_t n)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cq =
		(volatile struct xnvme_spec_base_completion_queue_entry *)qp->cq;
	int64_t deadline =
		(int64_t)wall_clock64() + (int64_t)timeout_ms * (int64_t)qp->clocks_per_ms;

	for (uint16_t k = 0; k < n; ++k) {
		uint16_t index = (qp->head + k) % qp->depth;
		volatile struct xnvme_spec_base_completion_queue_entry *cqe = &cq[index];
		// Past the wrap point the controller has already flipped the phase tag
		uint8_t expected_phase =
			((uint16_t)(qp->head + k) >= qp->depth) ? (qp->phase ^ 1) : qp->phase;
		const volatile uint32_t *dw3 = &((const volatile uint32_t *)cqe)[3];
		uint32_t dw;

		// The acquire load at system scope, as in xnvme_hip_reap_at_i()
		for (;;) {
			dw = __hip_atomic_load((const uint32_t *)dw3, __ATOMIC_ACQUIRE,
					       __HIP_MEMORY_SCOPE_SYSTEM);
			if (((dw >> 16) & 0x1) == expected_phase) {
				break;
			}
			if (qp->clocks_per_ms && ((int64_t)wall_clock64() >= deadline)) {
				return -EAGAIN;
			}
		}
		if ((uint16_t)(dw & 0xFFFF) != cid) {
			continue;
		}
		*cpl = *(struct xnvme_spec_base_completion_queue_entry *)cqe;
		return 0;
	}

	return -ENOENT;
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
 * tid >= batch_size only join them. Each thread finds the completion of its own command with
 * xnvme_hip_reap_cid(). Returns 0, -EAGAIN on timeout, -ENOENT when the completion is not among
 * the batch's, or the NVMe status: the Status Code Type in bits 10:8 and the Status Code in bits
 * 7:0. After -EAGAIN or -ENOENT on any thread, the head no longer matches the controller's
 * completions, and the queue must be destroyed.
 */
static inline __device__ int
xnvme_hip_cmd_io(struct xnvme_hip_queue *qp, union xnvme_cmd_sqe *cmd, size_t tid,
		 size_t batch_size)
{
	struct xnvme_spec_base_completion_queue_entry cpl = {};
	int err                                           = 0;

	if (tid < batch_size) {
		cmd->common.cdw0 = (uint32_t)xnvme_hip_bits_set(
			cmd->common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID, tid);
		xnvme_hip_enqueue_at_i(qp, cmd, tid);
		// The fence of thread 0 in xnvme_hip_sq_update() orders only thread 0's writes
		__threadfence_system();
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_hip_sq_update(qp, batch_size);
	}

	if (tid < batch_size) {
		err = xnvme_hip_reap_cid(qp, qp->timeout_ms, &cpl, tid, batch_size);
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_hip_cq_update(qp, batch_size);
	}

	if (err) {
		return err;
	}

	return (cpl.status & (XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT |
			      XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC)) >>
	       1;
}

#endif /* __HIPCC__ */

#ifdef __cplusplus
}
#endif

#endif /* __LIBXNVME_HIP_H */
