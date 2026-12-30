// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * An admin command may take longer than CAP.TO
 * =============================================
 *
 * Opens a controller on a BAR0 in host memory with CAP.TO of 500 ms, submits an admin command
 * whose completion a thread posts after one second, and expects nvme_admin_sync() to
 * collect it.
 *
 * An admin command that does not complete: nvme_qpair_submit_sync() is expected to return
 * -EAGAIN once its timeout is up, the negative errno it documents.
 *
 * A command that timed out and completes later: the next nvme_qpair_submit_sync() or
 * nvme_admin_sync() on the queue is expected to pass over its completion, wait for its
 * own, and free the request of the timed-out command, so the pool does not run dry and a cid in
 * flight is not handed out again. The completion of a cid not given up on is passed over without
 * freeing it, and given to the queue's cpl_other where one is set.
 *
 * No device is needed: the queues and the registers are host memory.
 */
#include <xnvme_be_upcie.h>
#include <pthread.h>

#define CAP_TO 1 ///< CAP.TO in units of 500 ms
#define CPL_DELAY_MS 1000
#define DEPTH 2
#define CID 7
#define NEVER_TIMEOUT_MS 50  ///< Time given to a command that never completes
#define LATE_DEPTH 4         ///< Queue depth for the tests with several commands in the queue
#define LATE_TIMEOUT_MS 1    ///< Time given to a command that completes late
#define WAIT_TIMEOUT_MS 1000 ///< Time given to a command that completes

struct poster {
	struct nvme_completion *cq;
	uint8_t phase;
};

static void *
post_late(void *arg)
{
	struct poster *p = arg;
	volatile struct nvme_completion *cqe = &p->cq[0];

	usleep(CPL_DELAY_MS * 1000);

	cqe->cid = CID;
	cqe->sqhd = 1;
	__atomic_store_n(&cqe->status, p->phase, __ATOMIC_RELEASE);

	return NULL;
}

static int
test_late(void)
{
	struct nvme_controller ctrlr = {0};
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct poster poster = {0};
	uint32_t sqdb = 0, cqdb = 0;
	pthread_t thread;
	uint64_t cap;
	uint8_t *bar0;
	int err;

	bar0 = calloc(1, 0x1000);
	assert(bar0);
	// CSTS reads 0, so the reset finds the controller not ready at once
	*(volatile uint64_t *)bar0 = (uint64_t)CAP_TO << 24;

	err = nvme_controller_reset_via_bar0(&ctrlr, bar0, &cap);
	assert(!err);

	ctrlr.aq.sq = calloc(DEPTH, sizeof(struct nvme_command));
	ctrlr.aq.cq = calloc(DEPTH, sizeof(struct nvme_completion));
	assert(ctrlr.aq.sq && ctrlr.aq.cq);
	ctrlr.aq.sqdb = &sqdb;
	ctrlr.aq.cqdb = &cqdb;
	ctrlr.aq.depth = DEPTH;
	ctrlr.aq.tail_last_written = UINT16_MAX;
	ctrlr.aq.phase = 1;

	poster.cq = ctrlr.aq.cq;
	poster.phase = ctrlr.aq.phase;
	err = pthread_create(&thread, NULL, post_late, &poster);
	assert(!err);

	cmd.opc = 0x80; ///< Format NVM
	err = nvme_admin_sync(&ctrlr, &cmd, CID, &cpl);

	pthread_join(thread, NULL);
	free(ctrlr.aq.sq);
	free(ctrlr.aq.cq);
	free(bar0);

	if (err) {
		printf("FAILED: an admin command completing after %d ms, past CAP.TO of %d ms, "
		       "returned err(%d)\n",
		       CPL_DELAY_MS, CAP_TO * 500, err);
		return 1;
	}

	printf("PASSED: an admin command completing past CAP.TO is collected\n");
	return 0;
}

static int
test_never(void)
{
	struct nvme_qpair qp = {0};
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	uint32_t sqdb = 0, cqdb = 0;
	int err;

	qp.sq = calloc(DEPTH, sizeof(struct nvme_command));
	qp.cq = calloc(DEPTH, sizeof(struct nvme_completion));
	qp.rpool = nvme_request_pool_alloc();
	assert(qp.sq && qp.cq && qp.rpool);
	nvme_request_pool_init(qp.rpool);
	qp.sqdb = &sqdb;
	qp.cqdb = &cqdb;
	qp.depth = DEPTH;
	qp.tail_last_written = UINT16_MAX;
	qp.phase = 1;

	cmd.opc = 0x6; ///< Identify
	err = nvme_qpair_submit_sync(&qp, &cmd, NEVER_TIMEOUT_MS, &cpl);

	// The command was submitted, not refused before it reached the queue
	assert(((struct nvme_command *)qp.sq)[0].opc == 0x6 && qp.tail == 1);

	free(qp.rpool);
	free(qp.sq);
	free(qp.cq);

	if (err != -EAGAIN) {
		printf("FAILED: an admin command that does not complete in %d ms returned "
		       "err(%d), "
		       "expected(%d)\n",
		       NEVER_TIMEOUT_MS, err, -EAGAIN);
		return 1;
	}

	printf("PASSED: an admin command that does not complete returns err(%d)\n", err);
	return 0;
}

/**
 * An admin queue in host memory, with a request pool, and the controller end of its CQ
 */
struct fakeq {
	struct nvme_controller ctrlr;
	uint32_t sqdb, cqdb;
	uint16_t cq_tail; ///< The controller's CQ tail
	uint8_t cq_phase; ///< The phase the controller writes
};

static void
fakeq_init(struct fakeq *f)
{
	struct nvme_qpair *qp = &f->ctrlr.aq;

	memset(f, 0, sizeof(*f));
	qp->sq = calloc(LATE_DEPTH, sizeof(struct nvme_command));
	qp->cq = calloc(LATE_DEPTH, sizeof(struct nvme_completion));
	qp->rpool = nvme_request_pool_alloc();
	assert(qp->sq && qp->cq && qp->rpool);
	nvme_request_pool_init(qp->rpool);
	qp->sqdb = &f->sqdb;
	qp->cqdb = &f->cqdb;
	qp->depth = LATE_DEPTH;
	qp->tail_last_written = UINT16_MAX;
	qp->phase = 1;
	f->cq_phase = 1;
	f->ctrlr.base.admin_timeout_ms = WAIT_TIMEOUT_MS;
}

static void
fakeq_term(struct fakeq *f)
{
	free(f->ctrlr.aq.rpool);
	free(f->ctrlr.aq.sq);
	free(f->ctrlr.aq.cq);
}

/**
 * Post a completion of the given cid at the next CQ slot, as the controller does
 */
static void
fakeq_post(struct fakeq *f, uint16_t cid, uint32_t cdw0)
{
	volatile struct nvme_completion *cqe =
		&((struct nvme_completion *)f->ctrlr.aq.cq)[f->cq_tail];

	cqe->cdw0 = cdw0;
	cqe->cid = cid;
	__atomic_store_n(&cqe->status, f->cq_phase, __ATOMIC_RELEASE);

	f->cq_tail++;
	if (f->cq_tail == LATE_DEPTH) {
		f->cq_tail = 0;
		f->cq_phase ^= 1;
	}
}

struct answer {
	struct fakeq *f;
	uint32_t sq_tail; ///< The SQ doorbell value that submits the command to answer
	uint32_t cdw0;
};

/**
 * Answer the command whose doorbell is awaited, by the cid read from the SQ
 */
static void *
answer_next(void *arg)
{
	struct answer *a = arg;
	struct nvme_command *sq = a->f->ctrlr.aq.sq;
	uint16_t slot = (a->sq_tail + LATE_DEPTH - 1) % LATE_DEPTH;

	while (__atomic_load_n(&a->f->sqdb, __ATOMIC_ACQUIRE) != a->sq_tail) {
		usleep(100);
	}
	fakeq_post(a->f, sq[slot].cid, a->cdw0);

	return NULL;
}

static int
test_late_not_taken(void)
{
	struct nvme_command cmd_a = {0}, cmd_b = {0};
	struct nvme_completion cpl = {0};
	struct answer answer = {0};
	struct fakeq f;
	pthread_t thread;
	int err;

	fakeq_init(&f);

	cmd_a.opc = 0x6; ///< Identify
	err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd_a, LATE_TIMEOUT_MS, &cpl);
	assert(err == -EAGAIN);
	fakeq_post(&f, cmd_a.cid, 0xA);

	answer.f = &f;
	answer.sq_tail = (f.ctrlr.aq.tail + 1) % LATE_DEPTH;
	answer.cdw0 = 0xB;
	err = pthread_create(&thread, NULL, answer_next, &answer);
	assert(!err);

	cmd_b.opc = 0xA; ///< Get Features
	err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd_b, WAIT_TIMEOUT_MS, &cpl);

	pthread_join(thread, NULL);
	fakeq_term(&f);

	if (err || cpl.cid != cmd_b.cid || cpl.cdw0 != 0xB) {
		printf("FAILED: a command after one that timed out returned err(%d), cpl.cid(%u) "
		       "cpl.cdw0(0x%x); expected err(0), cid(%u), cdw0(0xb)\n",
		       err, cpl.cid, cpl.cdw0, cmd_b.cid);
		return 1;
	}

	printf("PASSED: a command after one that timed out is given its own completion\n");
	return 0;
}

static int
test_late_frees(void)
{
	struct nvme_completion cpl = {0};
	struct fakeq f;
	int err = 0;

	fakeq_init(&f);

	for (int i = 0; i < NVME_REQUEST_POOL_LEN + 1; ++i) {
		struct nvme_command cmd = {0};

		cmd.opc = 0x6; ///< Identify
		err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd, LATE_TIMEOUT_MS, &cpl);
		if (err != -EAGAIN) {
			printf("FAILED: timed-out command %d of %d returned err(%d), "
			       "expected(%d)\n",
			       i + 1, NVME_REQUEST_POOL_LEN + 1, err, -EAGAIN);
			break;
		}
		fakeq_post(&f, cmd.cid, 0);
	}
	if (err == -EAGAIN && f.ctrlr.aq.rpool->top != NVME_REQUEST_POOL_LEN - 1) {
		printf("FAILED: pool top(%zu) after the timeouts, expected(%d)\n",
		       f.ctrlr.aq.rpool->top, NVME_REQUEST_POOL_LEN - 1);
		err = -EIO;
	}

	fakeq_term(&f);

	if (err != -EAGAIN) {
		return 1;
	}

	printf("PASSED: the request of a command that completes late is freed\n");
	return 0;
}

static int
test_cid_not_reused(void)
{
	struct nvme_command cmd_a = {0}, cmd_b = {0}, cmd_c = {0};
	struct nvme_completion cpl = {0};
	struct fakeq f;
	int err_b, err_c;

	fakeq_init(&f);

	cmd_a.opc = 0x6; ///< Identify
	err_b = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd_a, LATE_TIMEOUT_MS, &cpl);
	assert(err_b == -EAGAIN);
	fakeq_post(&f, cmd_a.cid, 0xA);

	cmd_b.opc = 0xA; ///< Get Features, never completes
	err_b = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd_b, NEVER_TIMEOUT_MS, &cpl);

	cmd_c.opc = 0x6; ///< Identify
	err_c = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd_c, LATE_TIMEOUT_MS, &cpl);

	fakeq_term(&f);

	if (err_b != -EAGAIN || err_c != -EAGAIN || cmd_c.cid == cmd_b.cid) {
		printf("FAILED: a command in flight with cid(%u), err(%d); the next has cid(%u), "
		       "err(%d)\n",
		       cmd_b.cid, err_b, cmd_c.cid, err_c);
		return 1;
	}

	printf("PASSED: the cid of a command in flight is not handed out again\n");
	return 0;
}

static int
test_unknown_cid(void)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct fakeq f;
	size_t top0, top;
	int err;

	fakeq_init(&f);
	top0 = f.ctrlr.aq.rpool->top;

	fakeq_post(&f, CID, 0);

	cmd.opc = 0x6; ///< Identify, never completes
	err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd, NEVER_TIMEOUT_MS, &cpl);
	top = f.ctrlr.aq.rpool->top;

	fakeq_term(&f);

	if (err != -EAGAIN || top != top0 - 1) {
		printf("FAILED: a command after the completion of cid(%d) not in flight returned "
		       "err(%d), pool top(%zu); expected err(%d), top(%zu)\n",
		       CID, err, top, -EAGAIN, top0 - 1);
		return 1;
	}

	printf("PASSED: the completion of a cid not given up on is passed over, not freed\n");
	return 0;
}

static int
test_admin_sync_skips(void)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct fakeq f;
	size_t top0, top;
	int err;

	fakeq_init(&f);
	top0 = f.ctrlr.aq.rpool->top;

	cmd.opc = 0x9; ///< Set Features
	err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd, LATE_TIMEOUT_MS, &cpl);
	assert(err == -EAGAIN);
	fakeq_post(&f, cmd.cid, 0xA);
	fakeq_post(&f, CID, 0xB);

	memset(&cmd, 0, sizeof(cmd));
	cmd.opc = 0x5; ///< Create I/O CQ
	err = nvme_admin_sync(&f.ctrlr, &cmd, CID, &cpl);
	top = f.ctrlr.aq.rpool->top;

	fakeq_term(&f);

	if (err || cpl.cid != CID || cpl.cdw0 != 0xB || top != top0) {
		printf("FAILED: nvme_admin_sync() after a timed-out command returned "
		       "err(%d), "
		       "cpl.cid(%u), pool top(%zu); expected err(0), cid(%d), top(%zu)\n",
		       err, cpl.cid, top, CID, top0);
		return 1;
	}

	printf("PASSED: nvme_admin_sync() frees a timed-out request and takes its own\n");
	return 0;
}

static int
test_free_clears_mark(void)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct nvme_request *req;
	struct fakeq f;
	uint16_t cid_a;
	size_t top0, top;
	int err;

	fakeq_init(&f);

	cmd.opc = 0x6; ///< Identify
	err = nvme_qpair_submit_sync(&f.ctrlr.aq, &cmd, LATE_TIMEOUT_MS, &cpl);
	assert(err == -EAGAIN);
	cid_a = cmd.cid;

	// The caller reaps the late completion itself and frees the request
	fakeq_post(&f, cid_a, 0xA);
	err = nvme_qpair_reap_cpl(&f.ctrlr.aq, WAIT_TIMEOUT_MS, &cpl);
	assert(!err && cpl.cid == cid_a);
	nvme_request_free(f.ctrlr.aq.rpool, cid_a);

	// The cid is handed out again, to a command that completes
	req = nvme_request_alloc(f.ctrlr.aq.rpool);
	assert(req && req->cid == cid_a);
	memset(&cmd, 0, sizeof(cmd));
	cmd.opc = 0x6; ///< Identify
	cmd.cid = req->cid;
	err = nvme_qpair_enqueue(&f.ctrlr.aq, &cmd);
	assert(!err);
	nvme_qpair_sqdb_update(&f.ctrlr.aq);
	fakeq_post(&f, req->cid, 0xC);
	fakeq_post(&f, CID, 0xB);
	top0 = f.ctrlr.aq.rpool->top;

	memset(&cmd, 0, sizeof(cmd));
	cmd.opc = 0x5; ///< Create I/O CQ
	err = nvme_admin_sync(&f.ctrlr, &cmd, CID, &cpl);
	top = f.ctrlr.aq.rpool->top;

	fakeq_term(&f);

	if (err || cpl.cid != CID || top != top0) {
		printf("FAILED: a freed and allocated again request was taken for timed out: "
		       "err(%d), cpl.cid(%u), pool top(%zu); expected err(0), cid(%d), top(%zu)\n",
		       err, cpl.cid, top, CID, top0);
		return 1;
	}

	printf("PASSED: a freed request is no longer taken for timed out\n");
	return 0;
}

struct taken {
	struct nvme_completion cpls[2];
	int n;
};

static void
take_other(void *arg, const struct nvme_completion *cpl)
{
	struct taken *t = arg;

	if (t->n < 2) {
		t->cpls[t->n] = *cpl;
	}
	t->n += 1;
}

static int
test_cpl_other(void)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct taken taken = {0};
	struct fakeq f;
	int err;

	fakeq_init(&f);
	f.ctrlr.aq.cpl_other = take_other;
	f.ctrlr.aq.cpl_other_arg = &taken;

	fakeq_post(&f, CID + 1, 0xE);
	fakeq_post(&f, CID, 0xB);

	cmd.opc = 0xA; ///< Get Features
	err = nvme_admin_sync(&f.ctrlr, &cmd, CID, &cpl);

	fakeq_term(&f);

	if (err || cpl.cid != CID || cpl.cdw0 != 0xB || taken.n != 1 ||
	    taken.cpls[0].cid != CID + 1 || taken.cpls[0].cdw0 != 0xE) {
		printf("FAILED: with cpl_other set, err(%d) cpl.cid(%u) cpl.cdw0(0x%x), cpl_other "
		       "called %d times with cid(%u) cdw0(0x%x); expected err(0) cid(%d) "
		       "cdw0(0xb), called once with cid(%d) cdw0(0xe)\n",
		       err, cpl.cid, cpl.cdw0, taken.n, taken.cpls[0].cid, taken.cpls[0].cdw0, CID,
		       CID + 1);
		return 1;
	}

	printf("PASSED: the completion of another cid goes to cpl_other\n");
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += test_late();
	failed += test_never();
	failed += test_late_not_taken();
	failed += test_late_frees();
	failed += test_cid_not_reused();
	failed += test_unknown_cid();
	failed += test_admin_sync_skips();
	failed += test_free_clears_mark();
	failed += test_cpl_other();

	return failed ? 1 : 0;
}
