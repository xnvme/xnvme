// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Queue pairs in memory the caller provides: created with xnvme_queue_desc_create(), and queues
 * from xnvme_queue_init_mirrored() whose completions a thread of the test copies. The tests submit
 * reads alone, so they leave the namespace untouched.
 */
#include <errno.h>
#include <libxnvme.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEPTH 64

static int
expect(const char *what, int got, int want)
{
	if (got != want) {
		xnvme_cli_pinf("FAILED: %s returned %d, expected %d", what, got, want);
		return 1;
	}

	return 0;
}

static int
desc_check(const struct xnvme_queue_desc *desc, uint32_t depth)
{
	uint32_t stride = desc->cqdb - desc->sqdb;

	if (!desc->qid || (desc->depth != depth) || (desc->phase != 1) || desc->rsvd[0] ||
	    desc->rsvd[1] || desc->rsvd[2]) {
		xnvme_cli_pinf("FAILED: qid(%u) depth(%u) phase(%u) for a queue of depth(%u)",
			       desc->qid, desc->depth, desc->phase, depth);
		return 1;
	}
	if ((desc->cqdb <= desc->sqdb) || (stride & (stride - 1)) || (stride < 4) ||
	    (desc->sqdb != 2 * desc->qid * stride) || (desc->cqdb + 4 > 4096)) {
		xnvme_cli_pinf("FAILED: qid(%u) has doorbells at sqdb(0x%x) cqdb(0x%x)", desc->qid,
			       desc->sqdb, desc->cqdb);
		return 1;
	}

	return 0;
}

static int
test_create(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_queue_desc first = {0}, second = {0}, again = {0};
	size_t align = 4096, host_nbytes, db_nbytes = 0;
	void *sq = NULL, *cq = NULL, *host = NULL;
	int err, fails = 0, fd;

	sq = xnvme_buf_alloc(dev, DEPTH * 64 * 2);
	cq = xnvme_buf_alloc(dev, 4096 * 2);
	if (!sq || !cq) {
		xnvme_cli_pinf("FAILED: xnvme_buf_alloc()");
		err = -ENOMEM;
		goto exit;
	}
	memset(cq, 0, 4096 * 2);

	fails += expect("a depth of 1", xnvme_queue_desc_create(dev, sq, cq, 1, &first), -ERANGE);
	fails += expect("a submission queue off a page boundary",
			xnvme_queue_desc_create(dev, (char *)sq + 64, cq, DEPTH, &first), -EINVAL);

	err = xnvme_buf_get_alignment(dev, &align);
	// xnvme_buf_register() takes whole units of the alignment, above 4096 on some backends
	host_nbytes = align > 4096 ? align : 4096;
	if (err || posix_memalign(&host, host_nbytes, host_nbytes)) {
		xnvme_cli_pinf("FAILED: memory for the unregistered case");
		err = err ? err : -ENOMEM;
		goto exit;
	}
	fails += expect("an unregistered completion queue",
			xnvme_queue_desc_create(dev, sq, host, DEPTH, &first), -EINVAL);

	err = xnvme_queue_desc_create(dev, sq, cq, DEPTH, &first);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create()", err);
		goto exit;
	}
	fails += desc_check(&first, DEPTH);

	err = xnvme_queue_desc_create(dev, (char *)sq + DEPTH * 64, (char *)cq + 4096, DEPTH,
				      &second);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create(), the second", err);
		goto exit;
	}
	fails += desc_check(&second, DEPTH);
	if (second.qid == first.qid) {
		xnvme_cli_pinf("FAILED: both queue pairs have qid(%u)", first.qid);
		fails += 1;
	}
	xnvme_cli_pinf("qid(%u) sqdb(0x%x) cqdb(0x%x); qid(%u) sqdb(0x%x) cqdb(0x%x)", first.qid,
		       first.sqdb, first.cqdb, second.qid, second.sqdb, second.cqdb);

	fd = xnvme_queue_desc_doorbells(dev, &db_nbytes);
	if (fd == -ENOTSUP) {
		xnvme_cli_pinf("INFO: the doorbells are not exported here, not checked");
	} else if (fd < 0) {
		xnvme_cli_perr("xnvme_queue_desc_doorbells()", fd);
		fails += 1;
	} else {
		off_t size = lseek(fd, 0, SEEK_END);

		if ((db_nbytes != 4096) || (size != (off_t)db_nbytes)) {
			xnvme_cli_pinf("FAILED: the doorbell dma-buf has %lld bytes, nbytes(%zu)",
				       (long long)size, db_nbytes);
			fails += 1;
		}
		close(fd);
	}

	fails += expect("deleting the first", xnvme_queue_desc_delete(dev, &first), 0);
	fails += expect("deleting the second", xnvme_queue_desc_delete(dev, &second), 0);

	err = xnvme_queue_desc_create(dev, sq, cq, DEPTH, &again);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create() after the deletes", err);
		goto exit;
	}
	if ((again.qid != first.qid) && (again.qid != second.qid)) {
		xnvme_cli_pinf("FAILED: qid(%u) after deleting qid(%u) and qid(%u)", again.qid,
			       first.qid, second.qid);
		fails += 1;
	}
	fails += expect("deleting it", xnvme_queue_desc_delete(dev, &again), 0);

	err = xnvme_buf_register(dev, host, host_nbytes);
	if ((err == -ENOSYS) || (err == -ENOTSUP)) {
		xnvme_cli_pinf("INFO: this memory is not registered here, not checked");
	} else if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		fails += 1;
	} else {
		memset(host, 0, host_nbytes);
		err = xnvme_queue_desc_create(dev, sq, host, DEPTH, &again);
		fails += expect("a registered completion queue", err, 0);
		if (!err) {
			fails += desc_check(&again, DEPTH);
			fails += expect("deleting it", xnvme_queue_desc_delete(dev, &again), 0);
		}
		fails += expect("xnvme_buf_unregister()", xnvme_buf_unregister(dev, host), 0);
	}

	err = fails ? -EIO : 0;

exit:
	free(host);
	xnvme_buf_free(dev, cq);
	xnvme_buf_free(dev, sq);

	return err;
}

#define MIRROR_QD 64
#define MIRROR_ROUNDS 8

struct copier {
	volatile uint32_t *cq;
	volatile uint32_t *mirror;
	uint32_t depth;
	atomic_int stop;
	uint64_t copied;
};

/* Each posted entry of the controller's CQ copied to the mirror, its phase tag's word last */
static void *
copier_run(void *arg)
{
	struct copier *c = arg;
	uint32_t head = 0, phase = 1;

	while (!atomic_load(&c->stop)) {
		volatile uint32_t *e = c->cq + 4 * head, *m = c->mirror + 4 * head;
		uint32_t dw3 = e[3];

		if (((dw3 >> 16) & 1) != phase) {
			continue;
		}
		atomic_thread_fence(memory_order_acquire);
		m[0] = e[0];
		m[1] = e[1];
		m[2] = e[2];
		atomic_thread_fence(memory_order_release);
		m[3] = dw3;
		c->copied += 1;
		if (++head == c->depth) {
			head = 0;
			phase ^= 1;
		}
	}

	return NULL;
}

static void
cb_count(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	uint64_t *completed = cb_arg;

	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		xnvme_cmd_ctx_pr(ctx, XNVME_PR_DEF);
	} else {
		*completed += 1;
	}
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

static int
read_lba(struct xnvme_cmd_ctx *ctx, uint32_t nsid, uint64_t slba, void *buf, size_t nbytes)
{
	struct xnvme_cmd_prep_nvm_read_args rd = {.nsid = nsid, .slba = slba};
	int err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &rd);

	return err ? err : xnvme_cmd_pass(ctx, buf, nbytes, NULL, 0);
}

/*
 * Read through a queue from xnvme_queue_create() whose completion queue lies in memory of the
 * test's; with 'mirrored', a thread copies each completion to the CPU's copy, otherwise the
 * submission queue is placed as well and the CPU reads the completion queue itself
 */
static int
_placed_reads(struct xnvme_cli *cli, int mirrored)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	uint32_t nsid = xnvme_dev_get_nsid(dev);
	size_t lba = geo->lba_nbytes, nbytes = MIRROR_QD * geo->lba_nbytes;
	struct copier c = {.depth = MIRROR_QD + 1};
	struct xnvme_queue_opts opts = {.capacity = MIRROR_QD};
	struct xnvme_queue *queue = NULL;
	void *sq = NULL, *cq = NULL, *mirror = NULL;
	char *got = NULL, *want = NULL;
	pthread_t thread;
	int started = 0, fails = 0, err;

	cq = xnvme_buf_alloc(dev, 4096);
	got = xnvme_buf_alloc(dev, nbytes);
	want = xnvme_buf_alloc(dev, nbytes);
	if (!cq || !got || !want) {
		xnvme_cli_pinf("FAILED: allocating the queues and buffers");
		err = -ENOMEM;
		goto exit;
	}
	memset(cq, 0, 4096);
	opts.cq = cq;

	if (mirrored) {
		if (posix_memalign(&mirror, 4096, 4096)) {
			xnvme_cli_pinf("FAILED: allocating the mirror");
			err = -ENOMEM;
			goto exit;
		}
		memset(mirror, 0, 4096);

		opts.cq_mirror = (char *)mirror + 16;
		fails += expect("a mirror off a page boundary",
				xnvme_queue_create(dev, &opts, &queue), -EINVAL);
		opts.cq = NULL;
		opts.cq_mirror = mirror;
		fails += expect("a mirror without a completion queue",
				xnvme_queue_create(dev, &opts, &queue), -EINVAL);
		opts.cq = cq;
	} else {
		/* MIRROR_QD + 1 entries of 64 bytes take more than a page */
		sq = xnvme_buf_alloc(dev, 8192);
		if (!sq) {
			xnvme_cli_pinf("FAILED: allocating the submission queue");
			err = -ENOMEM;
			goto exit;
		}
		memset(sq, 0, 8192);
		opts.sq = sq;
	}

	err = xnvme_queue_create(dev, &opts, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create()", err);
		goto exit;
	}
	if (mirrored) {
		c.cq = cq;
		c.mirror = mirror;
		err = pthread_create(&thread, NULL, copier_run, &c);
		if (err) {
			xnvme_cli_perr("pthread_create()", -err);
			err = -err;
			goto exit;
		}
		started = 1;
	}

	for (uint64_t round = 0; round < MIRROR_ROUNDS && !err; ++round) {
		uint64_t completed = 0, slba0 = (round * MIRROR_QD) % (geo->nsect - MIRROR_QD);

		memset(got, 0xa5, nbytes);
		xnvme_queue_set_cb(queue, cb_count, &completed);
		for (uint64_t i = 0; i < MIRROR_QD && !err; ++i) {
			struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(queue);

			err = read_lba(ctx, nsid, slba0 + i, got + i * lba, lba);
			if (err) {
				xnvme_cli_perr("submitting a read", err);
				xnvme_queue_put_cmd_ctx(queue, ctx);
			}
		}
		if (!err) {
			err = xnvme_queue_drain(queue);
			err = err < 0 ? err : 0;
		}
		for (uint64_t i = 0; i < MIRROR_QD && !err; ++i) {
			struct xnvme_cmd_ctx ctx = {0};

			xnvme_dev_get_cmd_ctx(dev, &ctx);
			err = read_lba(&ctx, nsid, slba0 + i, want + i * lba, lba);
			if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
				err = -EIO;
			}
		}
		if (err) {
			xnvme_cli_perr("round", err);
		} else if (completed != MIRROR_QD || memcmp(got, want, nbytes)) {
			xnvme_cli_pinf("FAILED: round %" PRIu64 ": %" PRIu64
				       " of %d reads completed, "
				       "data %s",
				       round, completed, MIRROR_QD,
				       memcmp(got, want, nbytes) ? "differs" : "matches");
			fails += 1;
		}
	}
	if (!err && mirrored) {
		xnvme_cli_pinf("%d rounds of %d reads; the thread copied %" PRIu64 " completions",
			       MIRROR_ROUNDS, MIRROR_QD, c.copied);
	} else if (!err) {
		xnvme_cli_pinf("%d rounds of %d reads", MIRROR_ROUNDS, MIRROR_QD);
	}
	err = err ? err : (fails ? -EIO : 0);

exit:
	if (started) {
		atomic_store(&c.stop, 1);
		pthread_join(thread, NULL);
	}
	if (queue && xnvme_queue_delete(queue) && !err) {
		xnvme_cli_pinf("FAILED: xnvme_queue_delete()");
		err = -EIO;
	}
	free(mirror);
	xnvme_buf_free(dev, sq);
	xnvme_buf_free(dev, want);
	xnvme_buf_free(dev, got);
	xnvme_buf_free(dev, cq);

	return err;
}

static int
test_mirror(struct xnvme_cli *cli)
{
	return _placed_reads(cli, 1);
}

static int
test_placed(struct xnvme_cli *cli)
{
	return _placed_reads(cli, 0);
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"create",
		"Create and delete queue pairs in memory the caller provides",
		"Create and delete queue pairs in memory the caller provides, check the "
		"descriptors, the doorbell dma-buf and the errors for memory that does not fit",
		test_create,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"mirror",
		"Read through a queue whose completions a thread copies to the CPU's copy",
		"Read through a queue from xnvme_queue_create() with 'cq_mirror', a thread of the "
		"test copying each completion from where the controller writes it, and compare "
		"with sync reads",
		test_mirror,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"placed",
		"Read through a queue whose submission and completion queues the test placed",
		"Read through a queue from xnvme_queue_create() with 'sq' and 'cq' in memory of "
		"the "
		"test's, and compare with sync reads",
		test_placed,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test queue pairs created in memory the caller provides",
	.descr_short = "Test queue pairs created in memory the caller provides",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
