// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * NVMe queues driven from CUDA kernels, on the queues of libxnvme
 *
 * Two arrangements, both on the upcie backend for a controller this process opened:
 *
 * GPU-initiated: xnvme_cuda_queue_create() places a queue pair in VRAM with
 * xnvme_queue_create() and 'external', maps the controller's doorbells for the GPU, and gives a
 * ::xnvme_cuda_queue in device memory. A kernel submits, rings the doorbells and reaps with the
 * device functions below, for example xnvme_cuda_cmd_io().
 *
 * GPU-assisted: xnvme_cuda_mirror_create() fills the 'cq' and 'cq_mirror' of a
 * ::xnvme_queue_opts for xnvme_queue_create(), with the completion queue in VRAM and a copy in
 * host memory that a resident kernel keeps. The CPU submits and reaps as on any queue, while the
 * controller writes its completions to VRAM beside the payloads.
 *
 * Both use the CUDA context current on the calling thread, the primary context of the device
 * that cudaSetDevice() selected unless the caller made another current. A queue holds at most
 * 512 commands, a power of 2, since each of its queues lies within one 64 KiB page of GPU memory.
 *
 * @note This API is experimental and may change without notice.
 *
 * @file xnvme_cuda.h
 */
#ifndef __XNVME_CUDA_H
#define __XNVME_CUDA_H

#include <stdint.h>
#include <libxnvme.h>

#ifdef __CUDACC__
#include <errno.h>

/**
 * A queue pair driven from a CUDA kernel, in device memory
 *
 * Create one with xnvme_cuda_queue_create() and pass the pointer to the kernel. One thread block
 * at a time uses a queue.
 *
 * The definition is visible to nvcc only; host code sees an opaque struct.
 *
 * @struct xnvme_cuda_queue
 */
struct xnvme_cuda_queue {
	void *sq;            ///< The submission queue, in VRAM
	void *cq;            ///< The completion queue, in VRAM
	void *sqdb;          ///< The SQ tail doorbell, as the GPU reaches it
	void *cqdb;          ///< The CQ head doorbell, as the GPU reaches it
	uint32_t qid;        ///< The identifier of the queue pair at the controller
	uint16_t depth;      ///< The number of entries in each queue, capacity + 1
	uint16_t tail;       ///< The submission queue tail
	uint16_t head;       ///< The completion queue head
	uint8_t phase;       ///< The phase tag of the completions of the current pass
	uint8_t rsvd[3];     ///< Zero
	uint32_t timeout_ms; ///< How long xnvme_cuda_reap_at_i() waits in xnvme_cuda_cmd_io()
};
#else
struct xnvme_cuda_queue;
#endif

/**
 * Completion queue memory of a GPU-assisted queue, see xnvme_cuda_mirror_create()
 *
 * @struct xnvme_cuda_mirror
 */
struct xnvme_cuda_mirror;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create a queue pair in VRAM, driven from a CUDA kernel
 *
 * The doorbells are reached through the controller's BAR0 in sysfs, which takes CAP_SYS_ADMIN,
 * and, where the GPU's IOMMU domain translates, through a mapping of BAR0 into that domain with
 * the iommu_map_pa module.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri(), on the upcie backend
 * @param capacity Commands outstanding at most, a power of 2 within [1,512]
 * @param[out] queue A device pointer to the queue, for a kernel argument
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-EINVAL` for a
 * capacity out of range, `-ENOTSUP` when the controller is served by another process or is not
 * on upcie, `-EPERM` when BAR0 cannot be mapped, and `-EPROTO` when the doorbells of the queue
 * lie past the page of doorbells the GPU reaches.
 */
int
xnvme_cuda_queue_create(struct xnvme_dev *dev, uint32_t capacity, struct xnvme_cuda_queue **queue);

/**
 * Delete a queue pair from xnvme_cuda_queue_create(), once no kernel uses it
 *
 * @param dev The device handle the queue was created with
 * @param queue The queue to delete
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 */
int
xnvme_cuda_queue_delete(struct xnvme_dev *dev, struct xnvme_cuda_queue *queue);

/**
 * Allocate the completion queue of a GPU-assisted queue, and its copy that a kernel keeps
 *
 * Sets 'cq' in 'opts' to a completion queue in VRAM, registered with 'dev', and 'cq_mirror' to
 * host memory that a resident kernel keeps a copy of 'cq' in. Pass 'opts' to xnvme_queue_create()
 * next, with the same capacity, and delete the queue before the mirror.
 *
 * The kernel runs on a stream of its own for as long as a mirror exists, so the device is never
 * idle: a call that synchronises the device, such as cudaDeviceSynchronize() or cudaFree() of
 * device memory, waits until the last mirror is deleted.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri(), on the upcie backend
 * @param opts The options of the queue to create, with 'capacity' a power of 2 within [1,512]
 * @param[out] mirror The memory, for xnvme_cuda_mirror_delete()
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-ENOSPC` when 64
 * mirrors or queues exist.
 */
int
xnvme_cuda_mirror_create(struct xnvme_dev *dev, struct xnvme_queue_opts *opts,
			 struct xnvme_cuda_mirror **mirror);

/**
 * Delete what xnvme_cuda_mirror_create() allocated, after the queue was deleted
 *
 * @param dev The device handle the mirror was created with
 * @param mirror The mirror to delete
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 */
int
xnvme_cuda_mirror_delete(struct xnvme_dev *dev, struct xnvme_cuda_mirror *mirror);

#ifdef __cplusplus
}
#endif

#ifdef __CUDACC__

/**
 * Read the field of bits that 'mask' selects in 'val', as xnvme_bits_get() does, in device code
 */
static inline __device__ uint64_t
xnvme_cuda_bits_get(uint64_t val, uint64_t mask)
{
	return (val & mask) / (mask & (~mask + 1));
}

/**
 * 'val' with the bits under 'mask' set to 'bits', as xnvme_bits_set() does, in device code
 */
static inline __device__ uint64_t
xnvme_cuda_bits_set(uint64_t val, uint64_t mask, uint64_t bits)
{
	return (val & ~mask) | ((bits * (mask & (~mask + 1))) & mask);
}

/** Nanoseconds of the GPU's global timer */
static inline __device__ uint64_t
xnvme_cuda_ns(void)
{
	uint64_t ns;

	asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(ns));

	return ns;
}

/**
 * Write a command into the submission queue at 'offset' entries past the tail
 *
 * Neither the tail nor its doorbell change; see xnvme_cuda_sq_update().
 */
static inline __device__ void
xnvme_cuda_enqueue_at_i(struct xnvme_cuda_queue *qp, union xnvme_cmd_sqe *cmd, uint16_t offset)
{
	union xnvme_cmd_sqe *sq = (union xnvme_cmd_sqe *)qp->sq;
	uint16_t index          = (qp->tail + offset) % qp->depth;
	const uint4 *src        = (const uint4 *)cmd;
	uint4 *dst              = (uint4 *)&sq[index];

#pragma unroll
	for (unsigned i = 0; i < sizeof(union xnvme_cmd_sqe) / sizeof(uint4); i++) {
		__stcg(&dst[i], src[i]);
	}
}

/** Advance the submission queue tail by 'increment' and ring its doorbell */
static inline __device__ void
xnvme_cuda_sq_update(struct xnvme_cuda_queue *qp, uint16_t increment)
{
	qp->tail = (qp->tail + increment) % qp->depth;
	__threadfence_system();
	*(volatile uint32_t *)qp->sqdb = qp->tail;
}

/**
 * Copy the completion 'offset' entries past the head once it is posted, within 'timeout_ms'
 *
 * Neither the head nor its doorbell change; see xnvme_cuda_cq_update().
 *
 * @return 0 on success, -EAGAIN on timeout
 */
static inline __device__ int
xnvme_cuda_reap_at_i(struct xnvme_cuda_queue *qp, uint32_t timeout_ms,
		     struct xnvme_spec_base_completion_queue_entry *cpl, uint16_t offset)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cq =
		(volatile struct xnvme_spec_base_completion_queue_entry *)qp->cq;
	uint16_t index = (qp->head + offset) % qp->depth;
	// An entry past the wrap is posted with the phase tag of the next pass
	uint8_t expected_phase =
		((uint16_t)(qp->head + offset) >= qp->depth) ? (qp->phase ^ 1) : qp->phase;
	uint64_t deadline = xnvme_cuda_ns() + (uint64_t)timeout_ms * 1000000;

	do {
		volatile struct xnvme_spec_base_completion_queue_entry *cqe = &cq[index];

		if (xnvme_cuda_bits_get(cqe->status,
					XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P) ==
		    expected_phase) {
			const volatile uint64_t *src = (const volatile uint64_t *)cqe;
			uint64_t *dst                = (uint64_t *)cpl;

			dst[0] = src[0];
			dst[1] = src[1];
			return 0;
		}
	} while (xnvme_cuda_ns() < deadline);

	return -EAGAIN;
}

/** Advance the completion queue head by 'increment' and ring its doorbell */
static inline __device__ void
xnvme_cuda_cq_update(struct xnvme_cuda_queue *qp, uint16_t increment)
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
 * Submit a command from each of the first 'batch_size' threads of a block and reap them
 *
 * Every thread of the block calls this, since it synchronises the block twice: thread 'tid' below
 * 'batch_size' writes its command at 'tid' past the tail, thread 0 rings the SQ doorbell, each
 * submitting thread waits for its completion, and thread 0 rings the CQ doorbell. 'batch_size' is
 * at most the capacity of the queue.
 *
 * @return 0 on success, -EAGAIN on a timeout, and the status code of the completion when it is
 * not success
 */
static inline __device__ int
xnvme_cuda_cmd_io(struct xnvme_cuda_queue *qp, union xnvme_cmd_sqe *cmd, size_t tid,
		  size_t batch_size)
{
	struct xnvme_spec_base_completion_queue_entry cpl = {0};
	int err                                           = 0;

	if (tid < batch_size) {
		cmd->common.cdw0 = (uint32_t)xnvme_cuda_bits_set(
			cmd->common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID, tid);
		xnvme_cuda_enqueue_at_i(qp, cmd, tid);
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_cuda_sq_update(qp, batch_size);
	}

	if (tid < batch_size) {
		err = xnvme_cuda_reap_at_i(qp, qp->timeout_ms, &cpl, tid);
	}

	__syncthreads();

	if (tid == 0 && batch_size) {
		xnvme_cuda_cq_update(qp, batch_size);
	}

	if (err) {
		return err;
	}

	return xnvme_cuda_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC);
}

#endif /* __CUDACC__ */

#endif /* __XNVME_CUDA_H */
