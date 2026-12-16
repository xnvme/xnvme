/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * NVMe I/O submitted and reaped by code running on an accelerator, without libxnvme
 *
 * The process that owns the controller creates an external queue with xnvme_queue_create() and
 * describes it with xnvme_queue_get_info(); xnvme_aisio_queue_check() decides from that
 * description whether the accelerator reaches the queue, and xnvme_aisio_queue_init() turns it,
 * and the addresses at which the accelerator reaches the queue memory and the doorbells, into a
 * ::xnvme_aisio_queue. Code on the accelerator then writes submission queue entries, rings the
 * submission queue doorbell, finds its completions by command identifier, and rings the
 * completion queue doorbell, with the functions below. xnvme_aisio_mirror_copy() is the other
 * arrangement: the CPU drives the queue, the controller posts its completions to accelerator
 * memory, and code on the accelerator copies them to the CPU's copy, the 'cq_mirror' of
 * ::xnvme_queue_opts.
 *
 * The header compiles as C, C++, CUDA, HIP and OpenCL C, needs nothing of libxnvme but
 * libxnvme_queue_info.h, and links to nothing; see xnvme_aisio_target.h for what it takes from
 * each compiler. The functions of a queue are called by one thread at a time, or by the threads
 * of one group in xnvme_aisio_io_group(). Errors are negative Linux errno values, since OpenCL C
 * has no errno.h.
 *
 * @note This API is experimental and may change without notice.
 *
 * @file xnvme_aisio.h
 */
#ifndef __XNVME_AISIO_H
#define __XNVME_AISIO_H

#include "../libxnvme_queue_info.h"
#include "xnvme_aisio_target.h"

#if defined(__OPENCL_C_VERSION__)
#define XNVME_AISIO_ASSERT_(cond, msg) _Static_assert(cond, msg);
#elif defined(__cplusplus)
#define XNVME_AISIO_ASSERT_(cond, msg) static_assert(cond, msg);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define XNVME_AISIO_ASSERT_(cond, msg) _Static_assert(cond, msg);
#else
#define XNVME_AISIO_ASSERT_(cond, msg)
#endif

#define XNVME_AISIO_ENOENT    (-2)   ///< -ENOENT
#define XNVME_AISIO_EINVAL    (-22)  ///< -EINVAL
#define XNVME_AISIO_ENOTSUP   (-95)  ///< -ENOTSUP
#define XNVME_AISIO_ETIMEDOUT (-110) ///< -ETIMEDOUT

#define XNVME_AISIO_OPC_FLUSH 0x00 ///< NVM Command Set: Flush
#define XNVME_AISIO_OPC_WRITE 0x01 ///< NVM Command Set: Write
#define XNVME_AISIO_OPC_READ  0x02 ///< NVM Command Set: Read

/**
 * A submission queue entry, as Dwords
 *
 * @struct xnvme_aisio_sqe
 */
struct xnvme_aisio_sqe {
	uint32_t cdw[16];
};
XNVME_AISIO_ASSERT_(sizeof(struct xnvme_aisio_sqe) == 64, "Incorrect size")

/**
 * A completion queue entry, as Dwords
 *
 * @struct xnvme_aisio_cqe
 */
struct xnvme_aisio_cqe {
	uint32_t cdw[4];
};
XNVME_AISIO_ASSERT_(sizeof(struct xnvme_aisio_cqe) == 16, "Incorrect size")

/**
 * A queue pair, as code on the accelerator drives it
 *
 * Holds addresses as integers, so that it is laid out the same for every compiler and holds no
 * pointer a kernel argument may not carry. Fill it with xnvme_aisio_queue_init() and place it
 * where the accelerator reads and writes it.
 *
 * @struct xnvme_aisio_queue
 */
struct xnvme_aisio_queue {
	uint64_t sq;      ///< The submission queue, as the accelerator reaches it
	uint64_t cq;      ///< The completion queue, as the accelerator reaches it
	uint64_t sqdb;    ///< The submission queue tail doorbell, as the accelerator reaches it
	uint64_t cqdb;    ///< The completion queue head doorbell, as the accelerator reaches it
	uint32_t qid;     ///< The identifier of the queue pair at the controller
	uint32_t depth;   ///< The number of entries in each queue
	uint32_t tail;    ///< The submission queue tail
	uint32_t head;    ///< The completion queue head
	uint32_t phase;   ///< The phase tag of the completions of the current pass
	uint32_t rsvd[3]; ///< Zero
};
XNVME_AISIO_ASSERT_(sizeof(struct xnvme_aisio_queue) == 64, "Incorrect size")

/**
 * A completion queue and the copy of it that xnvme_aisio_mirror_copy() keeps
 *
 * @struct xnvme_aisio_mirror
 */
struct xnvme_aisio_mirror {
	uint64_t cq;      ///< The completion queue the controller posts to
	uint64_t copy;    ///< The 'cq_mirror' of the queue, as the accelerator reaches it
	uint32_t depth;   ///< The number of entries in the completion queue, its capacity + 1
	uint32_t head;    ///< The next entry to copy; 0 at the start
	uint32_t phase;   ///< The phase tag of the entries of the current pass; 1 at the start
	uint32_t rsvd[3]; ///< Zero
};
XNVME_AISIO_ASSERT_(sizeof(struct xnvme_aisio_mirror) == 40, "Incorrect size")

#undef XNVME_AISIO_ASSERT_

#if defined(__CUDACC__) || defined(__HIP__) || defined(__HIPCC__)
#define XNVME_AISIO_HOST_FUNC static inline __host__ __device__
#else
#define XNVME_AISIO_HOST_FUNC static inline
#endif

/**
 * What an accelerator reaches besides memory of its own, see xnvme_aisio_queue_check()
 *
 * @enum xnvme_aisio_reach
 */
enum xnvme_aisio_reach {
	XNVME_AISIO_REACH_HOST   = 0x1, ///< Host memory, at addresses its runtime maps for it
	XNVME_AISIO_REACH_DMABUF = 0x2, ///< Memory of another device, by importing its dma-buf
	XNVME_AISIO_REACH_MMIO   = 0x4, ///< Registers in a BAR, through a mapping of its own
};

/**
 * Whether an accelerator at the PCI address 'owner' that reaches what 'reach' says reaches 'mem'
 *
 * Memory of the accelerator's own it reaches. Device memory of no known owner, 0, counts as
 * another device's.
 */
XNVME_AISIO_HOST_FUNC int
xnvme_aisio_mem_reached(const struct xnvme_mem_info *mem, uint32_t owner, uint32_t reach)
{
	int imports = (reach & XNVME_AISIO_REACH_DMABUF) && (mem->dmabuf_fd >= 0);

	switch (mem->kind) {
	case XNVME_MEM_KIND_HOST:
		return (reach & XNVME_AISIO_REACH_HOST) || imports;
	case XNVME_MEM_KIND_DEVICE:
		return (owner && (mem->owner == owner)) || imports;
	case XNVME_MEM_KIND_MMIO:
		return (reach & XNVME_AISIO_REACH_MMIO) || imports;
	default:
		return 0;
	}
}

/**
 * Decide from its description whether an accelerator drives an external queue
 *
 * Callable from the host side of every target, before xnvme_aisio_queue_init(). The
 * accelerator is at the PCI address 'owner', encoded as ::xnvme_mem_info does, and reaches what
 * 'reach' says besides its own memory; it drives the queue when it reaches both queues and the
 * doorbells.
 *
 * @return 0 when it drives the queue, XNVME_AISIO_ENOTSUP when it does not reach the
 * submission queue, the completion queue or the doorbells, and XNVME_AISIO_EINVAL when 'info'
 * is not of an external NVMe queue pair
 */
XNVME_AISIO_HOST_FUNC int
xnvme_aisio_queue_check(const struct xnvme_queue_info *info, uint32_t owner, uint32_t reach)
{
	if ((info->iface != XNVME_QUEUE_IFACE_NVME_PCIE) || !info->external) {
		return XNVME_AISIO_EINVAL;
	}
	if (!xnvme_aisio_mem_reached(&info->sq, owner, reach) ||
	    !xnvme_aisio_mem_reached(&info->cq, owner, reach) ||
	    !xnvme_aisio_mem_reached(&info->doorbells, owner, reach)) {
		return XNVME_AISIO_ENOTSUP;
	}

	return 0;
}

/**
 * Fill 'queue' from the description of an external queue
 *
 * Callable from the host side of every target. 'sq', 'cq' and 'doorbells' are the addresses at
 * which the accelerator reaches the submission queue, the completion queue and the page of
 * doorbells the description gives in 'sq', 'cq' and 'doorbells'; on the CPU, their 'va'.
 *
 * @return 0 on success, XNVME_AISIO_EINVAL when 'info' is not of an external NVMe queue pair
 */
XNVME_AISIO_HOST_FUNC int
xnvme_aisio_queue_init(struct xnvme_aisio_queue *queue, const struct xnvme_queue_info *info,
		       uint64_t sq, uint64_t cq, uint64_t doorbells)
{
	uint32_t i;

	if ((info->iface != XNVME_QUEUE_IFACE_NVME_PCIE) || !info->external ||
	    (info->nvme.sqe_nbytes != sizeof(struct xnvme_aisio_sqe)) ||
	    (info->nvme.cqe_nbytes != sizeof(struct xnvme_aisio_cqe)) || (info->nvme.depth < 2) ||
	    !sq || !cq || !doorbells) {
		return XNVME_AISIO_EINVAL;
	}

	queue->sq    = sq;
	queue->cq    = cq;
	queue->sqdb  = doorbells + info->nvme.sqdb;
	queue->cqdb  = doorbells + info->nvme.cqdb;
	queue->qid   = info->nvme.qid;
	queue->depth = info->nvme.depth;
	queue->tail  = 0;
	queue->head  = 0;
	queue->phase = info->nvme.phase;
	for (i = 0; i < 3; ++i) {
		queue->rsvd[i] = 0;
	}

	return 0;
}

/**
 * Fill 'sqe' with a Read, Write or Flush of the NVM Command Set, with PRPs
 *
 * @param sqe The entry to fill
 * @param opc XNVME_AISIO_OPC_READ, XNVME_AISIO_OPC_WRITE or XNVME_AISIO_OPC_FLUSH
 * @param cid The command identifier; xnvme_aisio_io_group() replaces it
 * @param nsid The namespace
 * @param slba The first logical block
 * @param nlb The number of logical blocks, 1 to 65536
 * @param prp1 PRP Entry 1, the bus address of the payload
 * @param prp2 PRP Entry 2: 0, the second page of the payload, or a PRP list
 */
XNVME_AISIO_FUNC void
xnvme_aisio_sqe_rw(struct xnvme_aisio_sqe *sqe, uint8_t opc, uint16_t cid, uint32_t nsid,
		   uint64_t slba, uint32_t nlb, uint64_t prp1, uint64_t prp2)
{
	uint32_t i;

	for (i = 0; i < 16; ++i) {
		sqe->cdw[i] = 0;
	}
	sqe->cdw[0] = (uint32_t)opc | ((uint32_t)cid << 16);
	sqe->cdw[1] = nsid;
	sqe->cdw[6] = (uint32_t)prp1;
	sqe->cdw[7] = (uint32_t)(prp1 >> 32);
	sqe->cdw[8] = (uint32_t)prp2;
	sqe->cdw[9] = (uint32_t)(prp2 >> 32);
	if (opc != XNVME_AISIO_OPC_FLUSH) {
		sqe->cdw[10] = (uint32_t)slba;
		sqe->cdw[11] = (uint32_t)(slba >> 32);
		sqe->cdw[12] = (nlb - 1) & 0xFFFF;
	}
}

/** Set the command identifier of 'sqe' */
XNVME_AISIO_FUNC void
xnvme_aisio_sqe_set_cid(struct xnvme_aisio_sqe *sqe, uint16_t cid)
{
	sqe->cdw[0] = (sqe->cdw[0] & 0xFFFF) | ((uint32_t)cid << 16);
}

/** The command identifier of the command 'cqe' completes */
XNVME_AISIO_FUNC uint16_t
xnvme_aisio_cqe_cid(const struct xnvme_aisio_cqe *cqe)
{
	return (uint16_t)(cqe->cdw[3] & 0xFFFF);
}

/** The Status Field of 'cqe' without the phase tag: 0 on success */
XNVME_AISIO_FUNC uint16_t
xnvme_aisio_cqe_status(const struct xnvme_aisio_cqe *cqe)
{
	return (uint16_t)(cqe->cdw[3] >> 17);
}

/**
 * Write 'sqe' into the submission queue 'offset' entries past the tail
 *
 * Neither the tail nor its doorbell change; see xnvme_aisio_sq_ring().
 */
XNVME_AISIO_FUNC void
xnvme_aisio_sq_write(XNVME_AISIO_GLOBAL struct xnvme_aisio_queue *queue,
		     const struct xnvme_aisio_sqe *sqe, uint32_t offset)
{
	XNVME_AISIO_GLOBAL uint32_t *slot =
		(XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)(queue->sq +
							   ((queue->tail + offset) %
							    queue->depth) *
								   sizeof(struct xnvme_aisio_sqe));
	uint32_t i;

	for (i = 0; i < 16; ++i) {
		slot[i] = sqe->cdw[i];
	}
}

/**
 * Advance the submission queue tail by 'n' and ring its doorbell
 *
 * The entries this thread wrote with xnvme_aisio_sq_write() reach the controller before the
 * doorbell. A thread that wrote an entry for another thread to ring calls XNVME_AISIO_FENCE()
 * after its write, and before the barrier the two threads share.
 */
XNVME_AISIO_FUNC void
xnvme_aisio_sq_ring(XNVME_AISIO_GLOBAL struct xnvme_aisio_queue *queue, uint32_t n)
{
	queue->tail = (queue->tail + n) % queue->depth;
	XNVME_AISIO_FENCE();
	*(volatile XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)queue->sqdb = queue->tail;
}

/**
 * Find the completion of command 'cid' among the 'n' entries from the head of the completion
 * queue
 *
 * Waits for each of the 'n' entries in turn to be posted, since the controller posts them in
 * order of the queue and not of submission, and copies the one completing 'cid' to 'cqe'. The
 * head and its doorbell do not change; see xnvme_aisio_cq_advance(). 'n' is the number of
 * commands submitted and not yet reaped, at most the capacity of the queue.
 *
 * @param queue The queue
 * @param n The number of entries to search
 * @param cid The command identifier to find
 * @param cqe The completion, on success
 * @param timeout_ns How long to wait for an entry to be posted; on a target without
 * XNVME_AISIO_NOW_NS(), a number of polls
 *
 * @return 0 on success, XNVME_AISIO_ETIMEDOUT when an entry is not posted in time, and
 * XNVME_AISIO_ENOENT when none of the 'n' entries completes 'cid'
 */
XNVME_AISIO_FUNC int
xnvme_aisio_cq_find(XNVME_AISIO_GLOBAL struct xnvme_aisio_queue *queue, uint32_t n, uint16_t cid,
		    struct xnvme_aisio_cqe *cqe, uint64_t timeout_ns)
{
	uint32_t k;

	for (k = 0; k < n; ++k) {
		uint32_t index = queue->head + k;
		uint32_t phase = queue->phase;
		volatile XNVME_AISIO_GLOBAL uint32_t *entry;
		uint32_t dw3;
#ifdef XNVME_AISIO_NOW_NS
		uint64_t deadline = XNVME_AISIO_NOW_NS() + timeout_ns;
#else
		uint64_t polls = 0;
#endif

		// An entry past the wrap is posted with the phase tag of the next pass
		if (index >= queue->depth) {
			index -= queue->depth;
			phase ^= 1;
		}
		entry = (volatile XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)(queue->cq +
									    index * sizeof(*cqe));
		for (dw3 = entry[3]; ((dw3 >> 16) & 1) != phase; dw3 = entry[3]) {
#ifdef XNVME_AISIO_NOW_NS
			if (XNVME_AISIO_NOW_NS() > deadline) {
#else
			if (++polls > timeout_ns) {
#endif
				return XNVME_AISIO_ETIMEDOUT;
			}
		}
		if ((uint16_t)(dw3 & 0xFFFF) != cid) {
			continue;
		}
		XNVME_AISIO_FENCE();
		cqe->cdw[0] = entry[0];
		cqe->cdw[1] = entry[1];
		cqe->cdw[2] = entry[2];
		cqe->cdw[3] = dw3;

		return 0;
	}

	return XNVME_AISIO_ENOENT;
}

/**
 * Advance the completion queue head by 'n' and ring its doorbell
 *
 * The entries are read before the controller is told it may post to them again.
 */
XNVME_AISIO_FUNC void
xnvme_aisio_cq_advance(XNVME_AISIO_GLOBAL struct xnvme_aisio_queue *queue, uint32_t n)
{
	uint32_t head = queue->head + n;

	if (head >= queue->depth) {
		head -= queue->depth;
		queue->phase ^= 1;
	}
	queue->head = head;
	XNVME_AISIO_FENCE();
	*(volatile XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)queue->cqdb = head;
}

#ifdef XNVME_AISIO_BARRIER
/**
 * Submit a command from each of the first 'n' threads of a group and reap them
 *
 * Every thread of the group calls this, since it waits at XNVME_AISIO_BARRIER() twice: thread
 * 'tid' below 'n' writes 'sqe' with the command identifier 'tid' at 'tid' past the tail, thread
 * 0 rings the submission queue doorbell, each submitting thread finds its completion, and thread
 * 0 rings the completion queue doorbell. 'n' is at most the capacity of the queue.
 *
 * @return 0 on success and to a thread with no command, 'tid' at or past 'n'; a negative value as
 * xnvme_aisio_cq_find() returns, and the status of the completion when it is not success
 */
XNVME_AISIO_FUNC int
xnvme_aisio_io_group(XNVME_AISIO_GLOBAL struct xnvme_aisio_queue *queue,
		     struct xnvme_aisio_sqe *sqe, uint32_t tid, uint32_t n, uint64_t timeout_ns)
{
	struct xnvme_aisio_cqe cqe;
	int err = 0;

	if (tid < n) {
		xnvme_aisio_sqe_set_cid(sqe, (uint16_t)tid);
		xnvme_aisio_sq_write(queue, sqe, tid);
		// The fence of thread 0 in xnvme_aisio_sq_ring() orders only thread 0's writes
		XNVME_AISIO_FENCE();
	}
	XNVME_AISIO_BARRIER();
	if (!tid && n) {
		xnvme_aisio_sq_ring(queue, n);
	}
	if (tid < n) {
		err = xnvme_aisio_cq_find(queue, n, (uint16_t)tid, &cqe, timeout_ns);
		if (!err) {
			err = (int)xnvme_aisio_cqe_status(&cqe);
		}
	}
	XNVME_AISIO_BARRIER();
	if (!tid && n) {
		xnvme_aisio_cq_advance(queue, n);
	}

	return err;
}
#endif

/**
 * Copy each completion posted since the last call to the CPU's copy of the completion queue
 *
 * The entry's Dword with the phase tag is written last, since the CPU takes an entry as posted
 * by that tag. Call it again and again for as long as the queue exists.
 *
 * @return The number of entries copied
 */
XNVME_AISIO_FUNC uint32_t
xnvme_aisio_mirror_copy(XNVME_AISIO_GLOBAL struct xnvme_aisio_mirror *mirror)
{
	uint32_t copied = 0;

	while (copied < mirror->depth) {
		volatile XNVME_AISIO_GLOBAL uint32_t *entry =
			(volatile XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)(mirror->cq +
									    mirror->head * 16);
		volatile XNVME_AISIO_GLOBAL uint32_t *copy =
			(volatile XNVME_AISIO_GLOBAL uint32_t *)(uintptr_t)(mirror->copy +
									    mirror->head * 16);
		uint32_t dw3 = entry[3];

		if (((dw3 >> 16) & 1) != mirror->phase) {
			break;
		}
		XNVME_AISIO_FENCE();
		copy[0] = entry[0];
		copy[1] = entry[1];
		copy[2] = entry[2];
		XNVME_AISIO_FENCE();
		copy[3] = dw3;
		copied += 1;
		if (++mirror->head == mirror->depth) {
			mirror->head = 0;
			mirror->phase ^= 1;
		}
	}

	return copied;
}

#endif /* __XNVME_AISIO_H */
