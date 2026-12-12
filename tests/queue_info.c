// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Queues in memory the caller provides, from xnvme_queue_create(): queues whose submission and
 * completion queues the test placed, and queues whose completions a thread of the test copies.
 * The tests submit reads alone, so they leave the namespace untouched.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // memfd_create() and the file seals
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libxnvme.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/udmabuf.h>

#define QD 64
#define ROUNDS 8
#define DEPTH (QD + 1)
#define SQ_NBYTES 8192 ///< DEPTH entries of 64 bytes take more than a page
#define CQ_NBYTES 4096
#define UDMABUF_NBYTES (64 * 1024)
#define UDMABUF_CQ_OFFSET SQ_NBYTES

static int
expect(const char *what, int got, int want)
{
	if (got != want) {
		xnvme_cli_pinf("FAILED: %s returned %d, expected %d", what, got, want);
		return 1;
	}

	return 0;
}

/**
 * Where the test places the queues: memory from xnvme_buf_alloc(), or a udmabuf registered with
 * xnvme_buf_register_dmabuf()
 */
struct mem {
	const char *name;
	char *vaddr;
	void *alloc; ///< What xnvme_buf_alloc() gave, which need not start on a page boundary
	int memfd;
	int fd;
	int registered;
};

static void
mem_release(struct xnvme_dev *dev, struct mem *mem)
{
	if (mem->registered) {
		xnvme_buf_unregister(dev, mem->vaddr);
	}
	if (mem->fd >= 0) {
		close(mem->fd);
		munmap(mem->vaddr, UDMABUF_NBYTES);
	} else if (mem->alloc) {
		xnvme_buf_free(dev, mem->alloc);
	}
	if (mem->memfd >= 0) {
		close(mem->memfd);
	}
	memset(mem, 0, sizeof(*mem));
	mem->memfd = -1;
	mem->fd = -1;
}

static int
mem_heap(struct xnvme_dev *dev, struct mem *mem)
{
	memset(mem, 0, sizeof(*mem));
	mem->name = "xnvme_buf_alloc()";
	mem->memfd = -1;
	mem->fd = -1;
	mem->alloc = xnvme_buf_alloc(dev, SQ_NBYTES + CQ_NBYTES + 4096);
	if (!mem->alloc) {
		return -ENOMEM;
	}
	mem->vaddr = (char *)(((uintptr_t)mem->alloc + 4095) & ~(uintptr_t)4095);

	return 0;
}

/* 1 when a udmabuf is registered, 0 when this system or backend registers none */
static int
mem_udmabuf(struct xnvme_dev *dev, struct mem *mem)
{
	struct udmabuf_create create = {0};
	int udev, err;

	memset(mem, 0, sizeof(*mem));
	mem->name = "a registered udmabuf";
	mem->fd = -1;
	mem->memfd = memfd_create("xnvme-test-queue-info", MFD_ALLOW_SEALING);
	udev = open("/dev/udmabuf", O_RDWR);
	if ((udev < 0) || (mem->memfd < 0) || ftruncate(mem->memfd, UDMABUF_NBYTES) ||
	    fcntl(mem->memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		xnvme_cli_pinf("INFO: no udmabuf here, queues in a dma-buf not checked");
		goto none;
	}
	mem->vaddr = mmap(NULL, UDMABUF_NBYTES, PROT_READ | PROT_WRITE, MAP_SHARED, mem->memfd, 0);
	if (mem->vaddr == MAP_FAILED) {
		mem->vaddr = NULL;
		goto none;
	}
	create.memfd = mem->memfd;
	create.size = UDMABUF_NBYTES;
	mem->fd = ioctl(udev, UDMABUF_CREATE, &create);
	if (mem->fd < 0) {
		xnvme_cli_pinf("INFO: UDMABUF_CREATE; errno(%d), queues in a dma-buf not checked",
			       errno);
		munmap(mem->vaddr, UDMABUF_NBYTES);
		mem->vaddr = NULL;
		goto none;
	}
	close(udev);

	err = xnvme_buf_register_dmabuf(dev, mem->fd, mem->vaddr);
	if (err) {
		xnvme_cli_pinf("INFO: a udmabuf is not registered here; err(%d), queues in a "
			       "dma-buf not checked",
			       err);
		close(mem->fd);
		munmap(mem->vaddr, UDMABUF_NBYTES);
		mem->vaddr = NULL;
		mem->fd = -1;
		goto none_closed;
	}
	mem->registered = 1;

	return 1;

none:
	if (udev >= 0) {
		close(udev);
	}
none_closed:
	if (mem->memfd >= 0) {
		close(mem->memfd);
	}
	mem->memfd = -1;

	return 0;
}

/**
 * A stand-in for a kernel on the device that keeps 'copy' a copy of 'cq': each entry in order,
 * once its phase tag says it is posted, its first 12 bytes and then the last 4, which hold the
 * phase tag
 */
struct copier {
	volatile uint32_t *cq;
	volatile uint32_t *copy;
	atomic_int stop;
	uint64_t copied;
};

static void *
copier_run(void *arg)
{
	struct copier *c = arg;
	uint32_t head = 0, phase = 1;

	while (!atomic_load(&c->stop)) {
		uint32_t dw3 = c->cq[head * 4 + 3];

		if (((dw3 >> 16) & 0x1) != phase) {
			continue;
		}
		atomic_thread_fence(memory_order_acquire);
		for (int i = 0; i < 3; ++i) {
			c->copy[head * 4 + i] = c->cq[head * 4 + i];
		}
		atomic_thread_fence(memory_order_release);
		c->copy[head * 4 + 3] = dw3;
		c->copied += 1;

		head += 1;
		if (head == DEPTH) {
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

/* ROUNDS times QD reads through 'queue', compared with synchronous reads of the same blocks */
static int
reads(struct xnvme_dev *dev, struct xnvme_queue *queue, char *got, char *want)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	uint32_t nsid = xnvme_dev_get_nsid(dev);
	size_t lba = geo->lba_nbytes, nbytes = QD * geo->lba_nbytes;
	int err = 0, fails = 0;

	for (uint64_t round = 0; round < ROUNDS && !err; ++round) {
		uint64_t completed = 0, slba0 = (round * QD) % (geo->nsect - QD);

		memset(got, 0xa5, nbytes);
		xnvme_queue_set_cb(queue, cb_count, &completed);
		for (uint64_t i = 0; i < QD && !err; ++i) {
			struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(queue);

			err = xnvme_nvm_read(ctx, nsid, slba0 + i, 0, got + i * lba, NULL);
			if (err) {
				xnvme_cli_perr("submitting a read", err);
				xnvme_queue_put_cmd_ctx(queue, ctx);
			}
		}
		if (!err) {
			err = xnvme_queue_drain(queue);
			err = err < 0 ? err : 0;
		}
		for (uint64_t i = 0; i < QD && !err; ++i) {
			struct xnvme_cmd_ctx ctx = {0};

			xnvme_dev_get_cmd_ctx(dev, &ctx);

			err = xnvme_nvm_read(&ctx, nsid, slba0 + i, 0, want + i * lba, NULL);
			if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
				err = -EIO;
			}
		}
		if (err) {
			xnvme_cli_perr("round", err);
		} else if (completed != QD || memcmp(got, want, nbytes)) {
			xnvme_cli_pinf("FAILED: round %" PRIu64 ": %" PRIu64
				       " of %d reads completed, data %s",
				       round, completed, QD,
				       memcmp(got, want, nbytes) ? "differs" : "matches");
			fails += 1;
		}
	}

	return err ? err : (fails ? -EIO : 0);
}

/*
 * Reads through a queue whose completion queue lies in 'mem'; with 'mirrored', a thread copies
 * each completion to the CPU's copy, otherwise the submission queue lies in 'mem' as well. A
 * controller served by another process places no submission queue that xNVMe drives, so there
 * the submission queue stays xNVMe's.
 */
static int
placed_reads(struct xnvme_cli *cli, struct mem *mem, int mirrored)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t nbytes = QD * geo->lba_nbytes;
	struct xnvme_queue_opts opts = {.capacity = QD};
	struct xnvme_queue *queue = NULL;
	struct copier c = {0};
	char *sq = mem->vaddr, *cq = mem->vaddr + SQ_NBYTES;
	char *got = NULL, *want = NULL;
	void *mirror = NULL;
	pthread_t thread;
	int started = 0, err;

	xnvme_cli_pinf("Queues in %s%s", mem->name, mirrored ? ", completions mirrored" : "");

	got = xnvme_buf_alloc(dev, nbytes);
	want = xnvme_buf_alloc(dev, nbytes);
	if (!got || !want) {
		xnvme_cli_pinf("FAILED: allocating the buffers");
		err = -ENOMEM;
		goto exit;
	}
	memset(sq, 0, SQ_NBYTES);
	memset(cq, 0, CQ_NBYTES);
	opts.cq = cq;

	if (mirrored) {
		if (posix_memalign(&mirror, 4096, CQ_NBYTES)) {
			xnvme_cli_pinf("FAILED: allocating the mirror");
			err = -ENOMEM;
			goto exit;
		}
		memset(mirror, 0, CQ_NBYTES);
		opts.cq_mirror = mirror;
	} else if (!cli->args.homi_id) {
		opts.sq = sq;
	} else {
		opts.sq = sq;
		err = xnvme_queue_create(dev, &opts, &queue);
		if (expect("a submission queue placed on a served controller", err, -ENOTSUP)) {
			if (!err) {
				xnvme_queue_delete(queue);
				queue = NULL;
			}
			err = -EIO;
			goto exit;
		}
		opts.sq = NULL;
	}

	err = xnvme_queue_create(dev, &opts, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create()", err);
		queue = NULL;
		goto exit;
	}
	if (mirrored) {
		c.cq = (void *)cq;
		c.copy = mirror;
		err = pthread_create(&thread, NULL, copier_run, &c);
		if (err) {
			xnvme_cli_perr("pthread_create()", -err);
			err = -err;
			goto exit;
		}
		started = 1;
	}

	err = reads(dev, queue, got, want);
	if (!err && mirrored) {
		xnvme_cli_pinf("%d rounds of %d reads; the thread copied %" PRIu64 " completions",
			       ROUNDS, QD, c.copied);
	} else if (!err) {
		xnvme_cli_pinf("%d rounds of %d reads", ROUNDS, QD);
	}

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
	xnvme_buf_free(dev, want);
	xnvme_buf_free(dev, got);

	return err;
}

/* The errors of a placement that does not fit, with queues in 'mem' */
static int
placed_errors(struct xnvme_dev *dev, struct mem *mem)
{
	struct xnvme_queue_opts opts = {.capacity = QD};
	struct xnvme_queue *queue = NULL;
	void *host = NULL;
	int fails = 0;

	if (posix_memalign(&host, 4096, CQ_NBYTES)) {
		xnvme_cli_pinf("FAILED: allocating unregistered memory");
		return 1;
	}

	opts.cq = mem->vaddr + SQ_NBYTES + 16;
	fails += expect("a completion queue off a page boundary",
			xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.cq = mem->vaddr + SQ_NBYTES;
	opts.cq_mirror = (char *)host + 16;
	fails += expect("a mirror off a page boundary", xnvme_queue_create(dev, &opts, &queue),
			-EINVAL);
	opts.cq = NULL;
	opts.cq_mirror = host;
	fails += expect("a mirror without a completion queue",
			xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.cq_mirror = NULL;
	opts.capacity = 3;
	opts.cq = mem->vaddr + SQ_NBYTES;
	fails += expect("a capacity that is not a power of 2",
			xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.capacity = QD;
	opts.cq = host;
	fails += expect("an unregistered completion queue", xnvme_queue_create(dev, &opts, &queue),
			-EINVAL);
	free(host);

	return fails;
}

static int
_placed(struct xnvme_cli *cli, int mirrored)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct mem mem = {.memfd = -1, .fd = -1};
	int ran = 0, fails = 0, err;

	if (!cli->args.homi_id) {
		err = mem_heap(dev, &mem);
		if (err) {
			xnvme_cli_perr("xnvme_buf_alloc()", err);
			return err;
		}
		if (!mirrored) {
			fails += placed_errors(dev, &mem);
		}
		fails += placed_reads(cli, &mem, mirrored) ? 1 : 0;
		mem_release(dev, &mem);
		ran += 1;
	}

	if (mem_udmabuf(dev, &mem)) {
		fails += placed_reads(cli, &mem, mirrored) ? 1 : 0;
		mem_release(dev, &mem);
		ran += 1;
	}
	if (!ran) {
		xnvme_cli_pinf("INFO: a served controller places queues in a registered dma-buf, "
			       "and none is registered here; not checked");
	}

	return fails ? -EIO : 0;
}

static int
test_mirror(struct xnvme_cli *cli)
{
	return _placed(cli, 1);
}

static int
test_placed(struct xnvme_cli *cli)
{
	return _placed(cli, 0);
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"mirror",
		"Read through a queue whose completions a thread copies to the CPU's copy",
		"Read through a queue from xnvme_queue_create() with 'cq_mirror', a thread of the "
		"test copying each completion from where the controller writes it, and compare "
		"with sync reads; the completion queue lies in memory from xnvme_buf_alloc() and "
		"in a registered udmabuf",
		test_mirror,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
	{
		"placed",
		"Read through a queue whose submission and completion queues the test placed",
		"Read through a queue from xnvme_queue_create() with 'sq' and 'cq' in memory from "
		"xnvme_buf_alloc() and in a registered udmabuf, compare with sync reads, and "
		"check the errors for a placement that does not fit",
		test_placed,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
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
