// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe Queue Pair Abstraction
 * ===========================
 *
 * This header defines a minimal software abstraction for managing NVMe queue pairs (SQ/CQ) in a
 * user-space NVMe driver context. It provides basic functionality for queue setup, submission,
 * completion handling, and doorbell notification.
 *
 * A queue pair is represented by 'struct nvme_qpair', which includes memory-mapped pointers to
 * the submission and completion queues, doorbell registers, and associated tracking state (head,
 * tail, phase).
 *
 * Key functions include:
 *
 * nvme_qpair_reap_cpl():    Polls the CQ for a completion, updates head/phase, and rings the
 *                           CQ doorbell.
 * nvme_qpair_reap_cid():    Reaps completions until the one of the given command identifier.
 * nvme_qpair_sqdb_update(): Notifies the controller by ringing the SQ doorbell.
 * nvme_qpair_enqueue():     Writes the given command into the SQ
 * nvme_qpair_submit_sync(): Submits a command and waits synchronously for its completion.
 *
 * SQ/CQ memory comes from a dmamem_heap; see nvme_qpair_init() and
 * nvme_qpair_term() in nvme_controller.h.
 *
 * See also: nvme_qid.h for queue ID (qid) management.
 *
 * @file nvme_qpair.h
 * @version 0.13.0
 */

struct nvme_qpair {
	void *sq;       ///< VA-Pointer to DMA-capable memory backing the Submission Queue (SQ)
	void *cq;       ///< VA-Pointer to DMA-capable memory backing the Completion Queue (CQ)
	void *sqdb;     ///< Pointer to Submission Queue Doorbell Register in bar0
	void *cqdb;     ///< Pointer to Completion Queue Doorbell Register in bar0
	uint32_t qid;   ///< The admin: queue-id == 0 ; io: queue-id > 0;
	uint16_t depth; ///< Length of the queue-pair
	uint16_t tail;  ///< Submissin Queue Tail Pointer
	uint16_t tail_last_written; ///< Last tail-value written to DB-reg. init to UINT16_MAX
	uint16_t head;              ///< Completion Queue Head Pointer
	uint8_t phase;
	uint8_t _rsdv[3];
	struct nvme_request_pool *rpool; ///< Command Identifier tracking and user-callback

	/**
	 * Called with each completion that nvme_qpair_reap_cid() takes and that is neither the
	 * one it waits for nor that of a command given up on, as the completion of an
	 * Asynchronous Event Request the caller keeps in flight; NULL drops them
	 */
	void (*cpl_other)(void *arg, const struct nvme_completion *cpl);
	void *cpl_other_arg; ///< Passed to cpl_other
};

/**
 * A queue pair as another process names it: heap offsets, not pointers
 *
 * The offsets are into the heap the queue was carved from. A process given it
 * derives the doorbells from its own BAR0 as nvme_qpair_init() does.
 */
struct nvme_ioqpair {
	uint64_t sq_offset;  ///< Submission queue, as a heap offset
	uint64_t cq_offset;  ///< Completion queue, as a heap offset
	uint64_t prp_offset; ///< PRP scratch for the client's request pool
	uint32_t qid;        ///< The identifier allocated, never zero
	uint16_t depth;      ///< Entries in the queue pair
	uint16_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ioqpair) == 32,
		    "nvme_ioqpair changed size; another process reads it as it is")

/**
 * What a user-space driver of a queue pair needs besides the queues' memory
 *
 * The driver writes each doorbell, 32 bits, with an entry index modulo the
 * depth, and takes a completion as posted by its phase tag. The doorbell
 * offsets count from NVME_REG_SQ0TDBL, so they are offsets into a range of
 * BAR0 exported from there, as UPCIE_IPC_OP_DEVICE_REGION_EXPORT and
 * vfio_device_bar_export_dmabuf() give it.
 */
struct nvme_qpair_info {
	uint32_t qid;        ///< The identifier of the queue pair at the controller
	uint32_t depth;      ///< Entries in each of the two queues
	uint16_t sqe_nbytes; ///< The length of a submission queue entry, from CC.IOSQES
	uint16_t cqe_nbytes; ///< The length of a completion queue entry, from CC.IOCQES
	uint32_t sqdb;       ///< Byte offset of the SQ tail doorbell from NVME_REG_SQ0TDBL
	uint32_t cqdb;       ///< Byte offset of the CQ head doorbell from NVME_REG_SQ0TDBL
	uint32_t phase;      ///< The phase tag of the completions of the first pass, 1
	uint32_t _rsvd[2];   ///< Zero
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_qpair_info) == 32,
		    "nvme_qpair_info changed size; another process reads it as it is")

/**
 * Describe the new queue pair @p qid of @p depth entries of a controller with
 * capabilities @p cap, enabled with configuration @p cc
 *
 * @return 0 on success, -EOVERFLOW when a doorbell offset does not fit 32 bits
 */
static inline int
nvme_qpair_info_init(struct nvme_qpair_info *info, uint64_t cap, uint32_t cc, uint32_t qid,
		     uint32_t depth)
{
	uint64_t cqdb = nvme_reg_cqhdbl(cap, qid) - NVME_REG_SQ0TDBL;

	memset(info, 0, sizeof(*info));
	if (cqdb > UINT32_MAX) {
		return -EOVERFLOW;
	}
	info->qid        = qid;
	info->depth      = depth;
	info->sqe_nbytes = 1U << nvme_reg_cc_get_iosqes(cc);
	info->cqe_nbytes = 1U << nvme_reg_cc_get_iocqes(cc);
	info->sqdb       = nvme_reg_sqtdbl(cap, qid) - NVME_REG_SQ0TDBL;
	info->cqdb       = cqdb;
	info->phase      = 1;

	return 0;
}

#define NVME_QPAIR_SPIN_NS 1000000 ///< Time a wait polls without sleeping, then 100 us per poll

static inline uint64_t
nvme_qpair_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/**
 * Take the next completion if the controller has posted it, and inform the controller via qp->cqdb
 *
 * @return 0 when a completion was taken into cpl, -EAGAIN when none is posted.
 */
static inline int
nvme_qpair_poll_cpl(struct nvme_qpair *qp, struct nvme_completion *cpl)
{
	struct nvme_completion *cqe = &((struct nvme_completion *)qp->cq)[qp->head];

	if ((cqe->cid == 0xFFFF) || ((cqe->status & 0x1) != qp->phase)) {
		return -EAGAIN;
	}

	// Read the rest of the entry only after the load that saw its phase
	dma_rmb();
	*cpl = *cqe;

	// Advance CQ head and toggle phase if wrapping
	qp->head++;
	if (qp->head == qp->depth) {
		qp->head = 0;
		qp->phase ^= 1;
	}

	mmio_write32(qp->cqdb, 0, qp->head);

	return 0;
}

/**
 * Called after a poll that found no completion, by a wait that started at start_ns
 *
 * @return 0 when the wait goes on, -EAGAIN when deadline_ns has passed.
 */
static inline int
nvme_qpair_wait_step(uint64_t start_ns, uint64_t deadline_ns)
{
	uint64_t now = nvme_qpair_now_ns();

	if (now >= deadline_ns) {
		return -EAGAIN;
	}
	if (now - start_ns >= NVME_QPAIR_SPIN_NS) {
		usleep(100);
	}

	return 0;
}

/**
 * Reaps at most a single completion and informs the controller via qp->cqdb
 *
 * @param qp A queue-pair as represented by 'struct nvme_qp'
 * @param cpl Completion when one is reaped
 * @param timeout_ms Timeout in milliseconds, measured with CLOCK_MONOTONIC; with 0 the queue is
 * polled once
 *
 * @return 0 when a completion was reaped into cpl, -EAGAIN when none arrived within timeout_ms.
 */
static inline int
nvme_qpair_reap_cpl(struct nvme_qpair *qp, int timeout_ms, struct nvme_completion *cpl)
{
	uint64_t start    = nvme_qpair_now_ns();
	uint64_t deadline = start + (uint64_t)timeout_ms * 1000000ULL;

	while (nvme_qpair_poll_cpl(qp, cpl)) {
		if (nvme_qpair_wait_step(start, deadline)) {
			return -EAGAIN;
		}
	}

	return 0;
}

/**
 * Reaps completions until the one of the given command identifier and returns it in cpl
 *
 * Completions of other commands are consumed on the way. The request of one that
 * nvme_qpair_submit_sync() gave up on is freed; any other goes to qp->cpl_other, or is
 * dropped without one. Thus, no other command may be in flight on the queue while this
 * runs, except those that timed out and those whose completion qp->cpl_other takes.
 *
 * @param qp A queue-pair as represented by 'struct nvme_qp'
 * @param cid The command identifier to wait for
 * @param timeout_ms Timeout in milliseconds, measured with CLOCK_MONOTONIC
 * @param cpl Completion when the one of cid is reaped; undefined on -EAGAIN
 *
 * @return 0 when the completion of cid was reaped into cpl, -EAGAIN when it did not arrive
 * within timeout_ms.
 */
static inline int
nvme_qpair_reap_cid(struct nvme_qpair *qp, uint16_t cid, int timeout_ms,
		    struct nvme_completion *cpl)
{
	uint64_t start    = nvme_qpair_now_ns();
	uint64_t deadline = start + (uint64_t)timeout_ms * 1000000ULL;

	for (;;) {
		if (nvme_qpair_poll_cpl(qp, cpl)) {
			if (nvme_qpair_wait_step(start, deadline)) {
				return -EAGAIN;
			}
			continue;
		}
		if (cpl->cid == cid) {
			return 0;
		}

		// The late completion of a command given up on; its request has no owner but this
		if (qp->rpool && cpl->cid < NVME_REQUEST_POOL_LEN &&
		    qp->rpool->reqs[cpl->cid].timedout) {
			nvme_request_free(qp->rpool, cpl->cid);
			continue;
		}
		if (qp->cpl_other) {
			qp->cpl_other(qp->cpl_other_arg, cpl);
			continue;
		}
		UPCIE_DEBUG("Dropping the completion of cid(%u) waiting for cid(%u)", cpl->cid,
			    cid);
	}
}

/**
 * Update the submission queue tail doorbell if needed.
 *
 * This function writes the current SQ tail index to the MMIO doorbell register
 * for the given queue pair, notifying the controller of new commands.
 * To avoid redundant MMIO writes, the function checks whether the tail value
 * has changed since the last call. The last written value is tracked in
 * nvme_qpair->tail_last_written.
 *
 * @param qp Pointer to the NVMe queue pair whose SQ doorbell should be updated.
 */
static inline void
nvme_qpair_sqdb_update(struct nvme_qpair *qp)
{
	if (qp->tail == qp->tail_last_written) {
		return;
	}

	// The controller must find the commands in the SQ by the time it sees the tail
	dma_wmb();
	mmio_write32(qp->sqdb, 0, qp->tail);
	qp->tail_last_written = qp->tail;
}

/**
 * Enqueue a command into an NVMe submission queue of a `nvme_qpair`
 *
 * That is, writes it into the submission queue memory and increments the tail-pointer, it does
 * **not** write the tail to the sq-doorbell.
 *
 * @param qp The queue-pair
 * @param cmd Command to submit
 * @param user Optional opaque pointer returned on completion
 *
 * @return On success 0 is returned. On error then negative errno is set to indicate the error.
 */
static inline int
nvme_qpair_enqueue(struct nvme_qpair *qp, struct nvme_command *cmd)
{
	volatile struct nvme_command *sq = qp->sq;

	sq[qp->tail] = *cmd;

	qp->tail = (qp->tail + 1) % qp->depth;

	return 0;
}

/**
 * Submits a command on the given qpair, waits for completion, and populates `cpl`.
 *
 * This is intended for synchronous I/O or Admin commands where the caller manages the payload
 * and sets up PRP1/PRP2 manually. The function does not modify or validate the PRP fields.
 *
 * The completion is taken by its cid with nvme_qpair_reap_cid(), so no other command may be in
 * flight on the qpair while this runs, except those that timed out here and those whose
 * completion qp->cpl_other takes.
 *
 * @param qp         Pointer to the submission queue pair.
 * @param cmd        Pointer to the command to submit; `cid` will be assigned.
 * @param timeout_ms Timeout in milliseconds to wait for command completion.
 * @param cpl        Pointer to a completion structure to receive the result.
 *
 * @return On success 0 is returned. On error, negative errno is returned to indicate the error:
 * -EAGAIN when no completion arrives within timeout_ms, -EIO when the completion reports an error,
 * -ENOMEM when the request pool is empty, every request held by a command in flight (with assert
 * enabled nvme_request_alloc() aborts instead, see the Caveat in nvme_request.h).
 * After -EAGAIN the request stays allocated, as the command may still complete. It is freed when a
 * later nvme_qpair_submit_sync() or nvme_admin_sync_dmamem() on the qpair reaps that completion.
 * A caller that reaps it itself, with nvme_qpair_reap_cpl(), frees it with nvme_request_free().
 */
static inline int
nvme_qpair_submit_sync(struct nvme_qpair *qp, struct nvme_command *cmd, int timeout_ms,
		       struct nvme_completion *cpl)
{
	struct nvme_request *req;
	int err;

	req = nvme_request_alloc(qp->rpool);
	if (!req) {
		UPCIE_DEBUG("FAILED: nvme_request_alloc(); errno(%d)", errno);
		return -errno;
	}
	cmd->cid = req->cid;

	err = nvme_qpair_enqueue(qp, cmd);
	if (err) {
		nvme_request_free(qp->rpool, req->cid);
		return err;
	}

	nvme_qpair_sqdb_update(qp);

	err = nvme_qpair_reap_cid(qp, req->cid, timeout_ms, cpl);
	if (err) {
		req->timedout = 1;
		return err;
	}

	nvme_request_free(qp->rpool, req->cid);

	if (cpl->status & 0x1FE) {
		err = -EIO;
	}

	return err;
}
