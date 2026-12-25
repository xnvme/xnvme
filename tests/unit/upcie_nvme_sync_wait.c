// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * How nvme_qpair_submit_sync() waits for a completion
 * ====================================================
 *
 * A command answered at once: a thread posts the completion of each command as soon as it sees
 * the SQ doorbell, and NCMDS commands are expected to take less than MAX_US_PER_CMD each. A
 * wait that sleeps 1 ms after a poll finding no completion takes at least 1 ms per command.
 *
 * A command that never completes: nvme_qpair_submit_sync() is expected to return -EAGAIN no
 * earlier than its timeout of NEVER_TIMEOUT_MS, measured with a clock, and to spend less than
 * MAX_CPU_MS of CPU time in that wait, so the wait does not poll without sleeping throughout.
 *
 * No device is needed: the queues and the registers are host memory.
 */
#include <xnvme_be_upcie.h>
#include <pthread.h>

#define DEPTH 4
#define NCMDS 2000
#define MAX_US_PER_CMD 250
#define WAIT_TIMEOUT_MS 1000
#define NEVER_TIMEOUT_MS 200
#define MAX_CPU_MS 50

struct fakeq {
	struct nvme_qpair qp;
	uint32_t sqdb, cqdb;
	uint16_t cq_tail; ///< The controller's CQ tail
	uint8_t cq_phase; ///< The phase the controller writes
};

static void
fakeq_init(struct fakeq *f)
{
	memset(f, 0, sizeof(*f));
	f->qp.sq = calloc(DEPTH, sizeof(struct nvme_command));
	f->qp.cq = calloc(DEPTH, sizeof(struct nvme_completion));
	f->qp.rpool = nvme_request_pool_alloc();
	assert(f->qp.sq && f->qp.cq && f->qp.rpool);
	nvme_request_pool_init(f->qp.rpool);
	f->qp.sqdb = &f->sqdb;
	f->qp.cqdb = &f->cqdb;
	f->qp.depth = DEPTH;
	f->qp.tail_last_written = UINT16_MAX;
	f->qp.phase = 1;
	f->cq_phase = 1;
}

static void
fakeq_term(struct fakeq *f)
{
	free(f->qp.rpool);
	free(f->qp.sq);
	free(f->qp.cq);
}

/**
 * Answer NCMDS commands, each as soon as the SQ doorbell moves past it
 */
static void *
answer_all(void *arg)
{
	struct fakeq *f = arg;
	struct nvme_command *sq = f->qp.sq;
	uint32_t seen = 0;

	for (int i = 0; i < NCMDS; ++i) {
		volatile struct nvme_completion *cqe;
		uint32_t tail;

		while ((tail = __atomic_load_n(&f->sqdb, __ATOMIC_ACQUIRE)) == seen) {
			;
		}
		seen = tail;

		cqe = &((struct nvme_completion *)f->qp.cq)[f->cq_tail];
		cqe->cid = sq[(tail + DEPTH - 1) % DEPTH].cid;
		__atomic_store_n(&cqe->status, f->cq_phase, __ATOMIC_RELEASE);

		f->cq_tail++;
		if (f->cq_tail == DEPTH) {
			f->cq_tail = 0;
			f->cq_phase ^= 1;
		}
	}

	return NULL;
}

static uint64_t
now_ns(clockid_t clk)
{
	struct timespec ts;

	clock_gettime(clk, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
test_answered_at_once(void)
{
	struct nvme_completion cpl = {0};
	struct fakeq f;
	pthread_t thread;
	uint64_t start, elapsed_us;
	int err = 0;

	fakeq_init(&f);
	err = pthread_create(&thread, NULL, answer_all, &f);
	assert(!err);

	start = now_ns(CLOCK_MONOTONIC);
	for (int i = 0; i < NCMDS; ++i) {
		struct nvme_command cmd = {0};

		cmd.opc = 0xA; ///< Get Features
		err = nvme_qpair_submit_sync(&f.qp, &cmd, WAIT_TIMEOUT_MS, &cpl);
		if (err) {
			printf("FAILED: command %d of %d returned err(%d)\n", i + 1, NCMDS, err);
			break;
		}
	}
	elapsed_us = (now_ns(CLOCK_MONOTONIC) - start) / 1000;

	pthread_join(thread, NULL);
	fakeq_term(&f);

	if (err) {
		return 1;
	}
	if (elapsed_us > (uint64_t)NCMDS * MAX_US_PER_CMD) {
		printf("FAILED: %d commands answered at once took %" PRIu64 " us, %" PRIu64
		       " us each; expected less than %d us each\n",
		       NCMDS, elapsed_us, elapsed_us / NCMDS, MAX_US_PER_CMD);
		return 1;
	}

	printf("PASSED: %d commands answered at once took %" PRIu64 " us each\n", NCMDS,
	       elapsed_us / NCMDS);
	return 0;
}

static int
test_never(void)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct fakeq f;
	uint64_t start, cpu_start, elapsed_ms, cpu_ms;
	int err;

	fakeq_init(&f);

	cmd.opc = 0x6; ///< Identify
	start = now_ns(CLOCK_MONOTONIC);
	cpu_start = now_ns(CLOCK_THREAD_CPUTIME_ID);
	err = nvme_qpair_submit_sync(&f.qp, &cmd, NEVER_TIMEOUT_MS, &cpl);
	cpu_ms = (now_ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start) / 1000000;
	elapsed_ms = (now_ns(CLOCK_MONOTONIC) - start) / 1000000;

	fakeq_term(&f);

	if (err != -EAGAIN || elapsed_ms < NEVER_TIMEOUT_MS || cpu_ms >= MAX_CPU_MS) {
		printf("FAILED: a command that never completes returned err(%d) after %" PRIu64
		       " ms, using %" PRIu64 " ms of CPU time; expected err(%d) after at least "
		       "%d ms, using less than %d ms\n",
		       err, elapsed_ms, cpu_ms, -EAGAIN, NEVER_TIMEOUT_MS, MAX_CPU_MS);
		return 1;
	}

	printf("PASSED: a command that never completes returned err(%d) after %" PRIu64
	       " ms, using %" PRIu64 " ms of CPU time\n",
	       err, elapsed_ms, cpu_ms);
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += test_answered_at_once();
	failed += test_never();

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
