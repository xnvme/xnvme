// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * GPU NVMe IO helpers for HIP
 *
 * Host-side queue management and device-side helpers for submitting NVMe commands from HIP
 * kernels using xNVMe's NVMe spec types, on the ``upcie-hip`` backend. A HIP source includes
 * hip/hip_runtime.h before libxnvme.h, since the device-side helpers use its functions and
 * libxnvme.h includes this header within extern "C".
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
#include <stddef.h>

/**
 * GPU-resident NVMe queue pair
 *
 * Instances live in HIP device memory. Create one via xnvme_hip_queue_create() and pass the
 * returned pointer as a kernel argument.
 *
 * With __HIPCC__ (hipcc compiling HIP kernels): the full definition is provided. This is
 * required for xnvme_hip_cmd_io().
 */
struct xnvme_hip_queue {
	void *sq;              ///< The Submission Queue (SQ), as the GPU reaches it
	void *cq;              ///< The Completion Queue (CQ), as the GPU reaches it
	void *sqdb;            ///< Where the GPU writes the SQ tail: the doorbell, or its relay
	void *cqdb;            ///< Where the GPU writes the CQ head: the doorbell, or its relay
	uint32_t qid;          ///< The identifier of the queue pair at the controller
	uint16_t depth;        ///< Entries in each queue
	uint16_t tail;         ///< Submission Queue Tail Pointer
	uint16_t head;         ///< Completion Queue Head Pointer
	uint8_t phase;         ///< Expected CQ phase bit; flips each time the CQ head wraps to 0
	uint8_t _rsvd[3];      ///< Padding to align timeout_ms to a 4-byte boundary
	uint32_t timeout_ms;   ///< Command timeout in milliseconds (derived from cap.to)
	uint64_t ticks_per_ms; ///< Ticks of wall_clock64() per millisecond; 0 when unknown
};
static_assert(sizeof(struct xnvme_hip_queue) == 64, "Incorrect size");
static_assert(offsetof(struct xnvme_hip_queue, timeout_ms) == 48, "Incorrect offset");
static_assert(offsetof(struct xnvme_hip_queue, ticks_per_ms) == 56, "Incorrect offset");
#else
/**
 * Opaque GPU-resident NVMe queue pair
 *
 * Instances live in HIP device memory. Create one via xnvme_hip_queue_create() and pass the
 * returned pointer as a kernel argument.
 *
 * Without __HIPCC__ (host C/C++ callers): only a forward declaration is visible
 */
struct xnvme_hip_queue;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create a GPU-resident NVMe IO queue
 *
 * Allocates a queue pair in HIP device memory and registers it with the NVMe controller. The
 * resulting pointer lives in device memory and can be passed directly as a HIP kernel argument.
 *
 * With ``XNVME_QUEUE_SQ_HOSTMEM`` in ``opts`` the submission queue is placed in host memory.
 *
 * The GPU writes the controller's doorbells itself, peer to peer. With
 * ``XNVME_QUEUE_DOORBELL_RELAY`` in ``opts``, the GPU writes the doorbell values to host memory
 * instead and a host thread copies them to the doorbells, for as long as such a queue exists.
 * The thread is named ``xnvme-hip-relay``.
 * The flag is required where HIP does not register the controller's BAR for the GPU. Where HIP
 * registers it, the flag still selects the relay, for a GPU whose stores to the BAR do not
 * reach the controller, as on an emulated GPU. The other queue options are ignored.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev   An xnvme_dev opened on an ``upcie-hip`` device
 * @param depth Number of IO slots in the queue
 * @param opts  Queue options, see ::xnvme_queue_opts; 0 for the defaults
 * @param queue On success, set to a device pointer to the GPU queue
 *
 * The queues lie in device memory the GPU does not cache, since the controller reads and writes
 * them behind the GPU's caches.
 *
 * @return 0 on success, -EINVAL for a depth outside [1,16383], -ENOTCONN when no ``upcie-hip``
 * device is open or the controller's BAR0 is not mapped in this process, -ENOTSUP when the GPU
 * does not reach the controller's doorbells and ``XNVME_QUEUE_DOORBELL_RELAY`` is not given,
 * -ENOSPC when 64 GPU-resident queues and completion queues of ``XNVME_QUEUE_P2P_CQ_MIRROR``
 * queues exist or the doorbells of no further controller can be recorded, -ERANGE when a queue
 * in device memory would span device pages at discontiguous bus addresses or, on a controller
 * served by a homi server, when the completion queue or a submission queue in device memory is
 * larger than one device page, another negative error code on failure
 */
int
xnvme_hip_queue_create(struct xnvme_dev *dev, uint16_t depth, int opts,
		       struct xnvme_hip_queue **queue);

/**
 * Destroy a GPU-resident NVMe IO queue
 *
 * Deletes the queue pair from the NVMe controller and frees the device memory. Destroy it before
 * closing the device that created it.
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
 * Read the field of bits that 'mask' selects in 'val', as xnvme_bits_get() does, in device code
 */
static inline __device__ uint64_t
xnvme_hip_bits_get(uint64_t val, uint64_t mask)
{
	return (val & mask) / (mask & (~mask + 1));
}

/**
 * 'val' with the bits under 'mask' set to 'bits', as xnvme_bits_set() does, in device code
 */
static inline __device__ uint64_t
xnvme_hip_bits_set(uint64_t val, uint64_t mask, uint64_t bits)
{
	return (val & ~mask) | ((bits * (mask & (~mask + 1))) & mask);
}

/**
 * Enqueue a command into an NVMe submission queue at a certain index
 *
 * That is, writes it into the submission queue memory. It does **not** increment the
 * tail-pointer or write the tail to the sq-doorbell.
 *
 * @param qp Pointer to the NVMe queue pair to submit command to
 * @param cmd Command to submit
 * @param offset Where to insert the Command in the queue in relation to the tail
 */
static inline __device__ void
xnvme_hip_enqueue_at_i(struct xnvme_hip_queue *qp, union xnvme_cmd_sqe *cmd, uint16_t offset)
{
	union xnvme_cmd_sqe *sq = (union xnvme_cmd_sqe *)qp->sq;
	uint16_t index = (qp->tail + offset) % qp->depth;
	const uint32_t *src = (const uint32_t *)cmd;
	volatile uint32_t *dst = (volatile uint32_t *)&sq[index];

	for (unsigned i = 0; i < sizeof(union xnvme_cmd_sqe) / sizeof(uint32_t); i++) {
		dst[i] = src[i];
	}
}

/**
 * Update the submission queue tail and tail doorbell
 *
 * This function updates the tail and writes it to the MMIO doorbell register for the given
 * queue pair, notifying the controller of new commands.
 *
 * @param qp Pointer to the NVMe queue pair whose SQ doorbell should be updated.
 * @param increment Number of commands to increment the tail by
 */
static inline __device__ void
xnvme_hip_sq_update(struct xnvme_hip_queue *qp, uint16_t increment)
{
	qp->tail = (qp->tail + increment) % qp->depth;
	__threadfence_system(); // the entries reach the controller before the doorbell
	*(volatile uint32_t *)qp->sqdb = qp->tail;
	__threadfence_system(); // a relayed doorbell is host memory, which the host thread polls
}

/**
 * Find the completion of command 'cid' among the 'n' entries from the completion queue head
 *
 * Waits for each of the 'n' entries in turn to be posted, since the controller posts them in the
 * order of the queue and not of submission, and copies the one completing 'cid' to 'cpl'. It does
 * **not** increment the head-pointer or write the head to the cq-doorbell.
 *
 * @param qp Pointer to the NVMe queue pair to reap completion from
 * @param timeout_ms Timeout in milliseconds, for each entry to be posted; none on a GPU that
 *                   reports no wall clock rate
 * @param cpl The completion, on success
 * @param cid The command identifier to find
 * @param n The number of commands submitted and not yet reaped
 *
 * @return 0 on success, -EAGAIN on timeout, -ENOENT when none of the 'n' entries completes 'cid'.
 *         After -EAGAIN or -ENOENT, the head no longer matches the controller's completions,
 *         and the queue must be destroyed with xnvme_hip_queue_destroy().
 */
static inline __device__ int
xnvme_hip_reap_cid(struct xnvme_hip_queue *qp, int timeout_ms,
		   struct xnvme_spec_base_completion_queue_entry *cpl, uint16_t cid, uint16_t n)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cq =
		(volatile struct xnvme_spec_base_completion_queue_entry *)qp->cq;

	for (uint16_t k = 0; k < n; ++k) {
		uint32_t index = (uint32_t)qp->head + k;
		// An entry past the wrap is posted with the phase tag of the next pass
		uint8_t phase = (index >= qp->depth) ? (qp->phase ^ 1) : qp->phase;
		uint64_t deadline = wall_clock64() + (uint64_t)timeout_ms * qp->ticks_per_ms;
		volatile struct xnvme_spec_base_completion_queue_entry *cqe =
			&cq[index % qp->depth];

		while (xnvme_hip_bits_get(cqe->status,
					  XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P) !=
		       phase) {
			if (qp->ticks_per_ms && (wall_clock64() > deadline)) {
				return -EAGAIN;
			}
		}
		if (cqe->cid != cid) {
			continue;
		}
		{
			const volatile uint64_t *src = (const volatile uint64_t *)cqe;
			uint64_t *dst = (uint64_t *)cpl;

			dst[0] = src[0];
			dst[1] = src[1];
		}
		return 0;
	}

	return -ENOENT;
}

/**
 * Reap the completion queue entry 'offset' entries from the head, once it is posted
 *
 * Unlike xnvme_hip_reap_cid(), this takes the entry by its position, whichever command it
 * completes, which suits a caller that counts completions rather than matching them. It does
 * **not** increment the head-pointer or write the head to the cq-doorbell.
 *
 * @param qp Pointer to the NVMe queue pair to reap completion from
 * @param timeout_ms Timeout in milliseconds; none on a GPU that reports no wall clock rate
 * @param cpl The completion, on success
 * @param offset Which entry to reap, counted from the head
 *
 * @return 0 on success, -EAGAIN on timeout
 */
static inline __device__ int
xnvme_hip_reap_at_i(struct xnvme_hip_queue *qp, int timeout_ms,
		    struct xnvme_spec_base_completion_queue_entry *cpl, uint16_t offset)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cq =
		(volatile struct xnvme_spec_base_completion_queue_entry *)qp->cq;
	uint32_t index = (uint32_t)qp->head + offset;
	// An entry past the wrap is posted with the phase tag of the next pass
	uint8_t phase = (index >= qp->depth) ? (qp->phase ^ 1) : qp->phase;
	uint64_t deadline = wall_clock64() + (uint64_t)timeout_ms * qp->ticks_per_ms;
	volatile struct xnvme_spec_base_completion_queue_entry *cqe = &cq[index % qp->depth];

	while (xnvme_hip_bits_get(cqe->status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P) !=
	       phase) {
		if (qp->ticks_per_ms && (wall_clock64() > deadline)) {
			return -EAGAIN;
		}
	}
	{
		const volatile uint64_t *src = (const volatile uint64_t *)cqe;
		uint64_t *dst = (uint64_t *)cpl;

		dst[0] = src[0];
		dst[1] = src[1];
	}

	return 0;
}

/**
 * Update the completion queue head and head doorbell
 *
 * This function updates the head and writes it to the MMIO doorbell register for the given
 * queue pair, notifying the controller that all completions have been reaped.
 *
 * @param qp Pointer to the NVMe queue pair whose CQ doorbell should be updated.
 * @param increment Number of commands to increment the head by
 */
static inline __device__ void
xnvme_hip_cq_update(struct xnvme_hip_queue *qp, uint16_t increment)
{
	uint16_t new_head = qp->head + increment;

	if (new_head >= qp->depth) {
		new_head -= qp->depth;
		qp->phase ^= 1;
	}
	qp->head = new_head;
	__threadfence_system(); // the entries are read before the controller may reuse them
	*(volatile uint32_t *)qp->cqdb = qp->head;
	__threadfence_system(); // a relayed doorbell is host memory, which the host thread polls
}

/**
 * Submit an NVMe command and reap its completion from a HIP kernel
 *
 * The intention is to use this in a HIP kernel where the block size is equal to the queue depth
 * and the number of blocks is equal to the number of queues.
 *
 * The function works as follows:
 *   1) Each active thread (tid < batch_size) enqueues its command with
 *      `xnvme_hip_enqueue_at_i()` where offset == thread index, and command identifier tid
 *   2) A block barrier ensures all commands are written before continuing
 *   3) **Only** the first thread in the block calls `xnvme_hip_sq_update()` with
 *      increment == batch_size
 *   4) Each active thread finds the completion of its command with `xnvme_hip_reap_cid()`
 *   5) A block barrier ensures all completions are reaped before continuing
 *   6) **Only** the first thread in the block calls `xnvme_hip_cq_update()` with
 *      increment == batch_size
 *
 * Inactive threads (tid >= batch_size) participate in the barriers but do not submit or reap
 * commands and return 0. This allows partial rounds where fewer than blockDim.x IOs are needed
 * without breaking the collective barrier contract.
 *
 * @param qp         GPU queue pair (from xnvme_hip_queue_create())
 * @param cmd        Command to submit (only read for tid < batch_size)
 * @param tid        Thread index within the block (threadIdx.x)
 * @param batch_size Number of IOs to submit; threads with tid >= batch_size participate in
 *                   barriers but do not submit or reap
 *
 * @return 0 on success. -EAGAIN on completion timeout, -ENOENT when the completion is not among
 *         the batch's. On device error, the positive NVMe status: the Status Code Type in bits
 *         10:8 and the Status Code in bits 7:0. After -EAGAIN or -ENOENT on any thread, the head
 *         no longer matches the controller's completions, and the queue must be destroyed with
 *         xnvme_hip_queue_destroy().
 */
static inline __device__ int
xnvme_hip_cmd_io(struct xnvme_hip_queue *qp, union xnvme_cmd_sqe *cmd, size_t tid,
		 size_t batch_size)
{
	struct xnvme_spec_base_completion_queue_entry cpl = {0};
	int err = 0;

	if (tid < batch_size) {
		cmd->common.cdw0 = (uint32_t)xnvme_hip_bits_set(
			cmd->common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID, tid);
		xnvme_hip_enqueue_at_i(qp, cmd, tid);
		__threadfence_system(); // thread 0's fence orders only its own entry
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

	return xnvme_hip_bits_get(cpl.status,
				  XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT |
					  XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC);
}

#endif /* __HIPCC__ */

#ifdef __cplusplus
}
#endif

#endif /* __LIBXNVME_HIP_H */
