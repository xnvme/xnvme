// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * xnvme_aisio.h compiled for the CPU and driving an external queue, as code on an accelerator
 * would: threads of the test stand in for the threads of a kernel. The tests submit reads alone,
 * so they leave the namespace untouched.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // clock_gettime() and pthread_barrier_t
#endif
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <libxnvme.h>

static pthread_barrier_t g_barrier;
#define XNVME_AISIO_BARRIER() pthread_barrier_wait(&g_barrier)
#include <xnvme_aisio/xnvme_aisio.h>

#define SLOT_NBYTES 4096
#define TIMEOUT_NS (5ULL * 1000 * 1000 * 1000)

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
dev_open(struct xnvme_cli *cli, struct xnvme_dev **dev)
{
	struct xnvme_opts opts = {0};
	int err;

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}
	err = xnvme_dev_open_uri(cli->args.uri, &opts, dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
	}

	return err;
}

/* The memory of an external queue and the payloads of 'nslots' commands of a logical block */
struct fixture {
	struct xnvme_dev *dev;
	struct xnvme_queue *xq;
	struct xnvme_queue_info info;
	struct xnvme_aisio_queue queue;
	void *sq;
	void *cq;
	char *payload;
	uint64_t *prps;
	uint32_t nslots;
	uint32_t nsid;
	size_t lba_nbytes;
};

static void
fixture_term(struct fixture *f)
{
	if (f->xq) {
		xnvme_queue_delete(f->xq);
	}
	free(f->prps);
	xnvme_buf_free(f->dev, f->payload);
	xnvme_buf_free(f->dev, f->cq);
	xnvme_buf_free(f->dev, f->sq);
}

static int
fixture_init(struct fixture *f, struct xnvme_dev *dev, uint32_t capacity, uint32_t nslots)
{
	struct xnvme_queue_opts opts = {.capacity = capacity, .external = true};
	int err;

	memset(f, 0, sizeof(*f));
	f->dev = dev;
	f->nslots = nslots;
	f->nsid = xnvme_dev_get_nsid(dev);
	f->lba_nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	if (f->lba_nbytes > SLOT_NBYTES) {
		xnvme_cli_pinf("FAILED: a logical block of %zu bytes", f->lba_nbytes);
		return -EINVAL;
	}

	f->sq = xnvme_buf_alloc(dev, (capacity + 1) * 64);
	f->cq = xnvme_buf_alloc(dev, (capacity + 1) * 16);
	f->payload = xnvme_buf_alloc(dev, (size_t)nslots * SLOT_NBYTES);
	f->prps = calloc(nslots, sizeof(*f->prps));
	if (!f->sq || !f->cq || !f->payload || !f->prps) {
		xnvme_cli_pinf("FAILED: allocating the queues and payloads");
		fixture_term(f);
		return -ENOMEM;
	}
	memset(f->cq, 0, (capacity + 1) * 16);
	for (uint32_t i = 0; i < nslots; ++i) {
		err = xnvme_buf_vtophys(dev, f->payload + (size_t)i * SLOT_NBYTES, &f->prps[i]);
		if (err) {
			xnvme_cli_perr("xnvme_buf_vtophys()", err);
			fixture_term(f);
			return err;
		}
	}

	opts.sq = f->sq;
	opts.cq = f->cq;
	err = xnvme_queue_create(dev, &opts, &f->xq);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create(), external", err);
		f->xq = NULL;
		fixture_term(f);
		return err;
	}
	err = xnvme_queue_get_info(f->xq, &f->info);
	err = err ? err
		  : xnvme_aisio_queue_init(&f->queue, &f->info, f->info.sq.va, f->info.cq.va,
					   f->info.doorbells.va);
	if (err) {
		xnvme_cli_perr("describing the queue", err);
		fixture_term(f);
	}

	return err;
}

/* The payload of slot 'slot' compared with a synchronous read of 'slba' */
static int
fixture_check(struct fixture *f, uint32_t slot, uint64_t slba)
{
	struct xnvme_cmd_prep_nvm_read_args rd = {.nsid = f->nsid, .slba = slba};
	struct xnvme_cmd_ctx ctx = {0};
	char *want;
	int err;

	want = xnvme_buf_alloc(f->dev, f->lba_nbytes);
	if (!want) {
		return -ENOMEM;
	}
	xnvme_dev_get_cmd_ctx(f->dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
	err = err ? err : xnvme_cmd_pass(&ctx, want, f->lba_nbytes, NULL, 0);
	if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = -EIO;
	}
	if (!err && memcmp(want, f->payload + (size_t)slot * SLOT_NBYTES, f->lba_nbytes)) {
		xnvme_cli_pinf("FAILED: the data of LBA %llu differs", (unsigned long long)slba);
		err = -EIO;
	}
	xnvme_buf_free(f->dev, want);

	return err;
}

#define FIND_CAPACITY 64
#define FIND_BATCHES 3
#define FIND_CID_BASE 0x100

/*
 * One thread submits a batch of reads with command identifiers of its choosing, filling the
 * queue, and finds their completions in the reverse order of submission; the batches wrap the
 * queues, so the later ones are found by the phase tag of the next pass
 */
static int
find_on(struct xnvme_dev *dev)
{
	struct xnvme_queue_opts plain_opts = {.capacity = 8};
	struct xnvme_queue_info plain_info = {0};
	struct xnvme_aisio_queue other = {0};
	struct xnvme_queue *plain = NULL;
	struct xnvme_aisio_cqe cqe;
	struct fixture f;
	int err, fails = 0;

	err = xnvme_queue_create(dev, &plain_opts, &plain);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create(), a queue xNVMe drives", err);
		return err;
	}
	err = xnvme_queue_get_info(plain, &plain_info);
	xnvme_queue_delete(plain);
	if (err) {
		xnvme_cli_perr("xnvme_queue_get_info()", err);
		return err;
	}
	fails += expect("xnvme_aisio_queue_init() of a queue xNVMe drives",
			xnvme_aisio_queue_init(&other, &plain_info, 4096, 4096, 4096),
			XNVME_AISIO_EINVAL);

	err = fixture_init(&f, dev, FIND_CAPACITY, FIND_CAPACITY);
	if (err) {
		return err;
	}
	fails += expect("xnvme_aisio_queue_init() without the doorbells",
			xnvme_aisio_queue_init(&other, &f.info, f.info.sq.va, f.info.cq.va, 0),
			XNVME_AISIO_EINVAL);

	for (uint32_t batch = 0; batch < FIND_BATCHES; ++batch) {
		for (uint32_t i = 0; i < FIND_CAPACITY; ++i) {
			struct xnvme_aisio_sqe sqe;

			xnvme_aisio_sqe_rw(&sqe, XNVME_AISIO_OPC_READ, FIND_CID_BASE + i, f.nsid,
					   batch * FIND_CAPACITY + i, 1, f.prps[i], 0);
			xnvme_aisio_sq_write(&f.queue, &sqe, i);
		}
		xnvme_aisio_sq_ring(&f.queue, FIND_CAPACITY);

		for (uint32_t i = FIND_CAPACITY; i-- > 0;) {
			err = xnvme_aisio_cq_find(&f.queue, FIND_CAPACITY, FIND_CID_BASE + i, &cqe,
						  TIMEOUT_NS);
			if (err || xnvme_aisio_cqe_status(&cqe) ||
			    (xnvme_aisio_cqe_cid(&cqe) != FIND_CID_BASE + i)) {
				xnvme_cli_pinf("FAILED: batch(%u) cid(0x%x) err(%d) status(0x%x)",
					       batch, FIND_CID_BASE + i, err,
					       err ? 0 : xnvme_aisio_cqe_status(&cqe));
				fails += 1;
			}
		}
		fails +=
			expect("finding a command identifier not submitted",
			       xnvme_aisio_cq_find(&f.queue, FIND_CAPACITY, 0x7, &cqe, TIMEOUT_NS),
			       XNVME_AISIO_ENOENT);
		xnvme_aisio_cq_advance(&f.queue, FIND_CAPACITY);

		for (uint32_t i = 0; i < FIND_CAPACITY && !fails; ++i) {
			fails += expect("comparing with a synchronous read",
					fixture_check(&f, i, batch * FIND_CAPACITY + i), 0);
		}
	}
	fails += expect("finding a completion of nothing submitted",
			xnvme_aisio_cq_find(&f.queue, 1, FIND_CID_BASE, &cqe, 1000 * 1000),
			XNVME_AISIO_ETIMEDOUT);

	fixture_term(&f);

	return fails ? -EIO : 0;
}

#define GROUP_NTHREADS 32
#define GROUP_ROUNDS 8

struct group_arg {
	struct fixture *f;
	uint32_t tid;
	int err;
};

static void *
group_run(void *arg)
{
	struct group_arg *a = arg;
	struct fixture *f = a->f;

	for (uint32_t round = 0; round < GROUP_ROUNDS; ++round) {
		uint32_t slot = round * GROUP_NTHREADS + a->tid;
		struct xnvme_aisio_sqe sqe;
		int err;

		xnvme_aisio_sqe_rw(&sqe, XNVME_AISIO_OPC_READ, 0, f->nsid, slot, 1, f->prps[slot],
				   0);
		err = xnvme_aisio_io_group(&f->queue, &sqe, a->tid, GROUP_NTHREADS, TIMEOUT_NS);
		if (err && !a->err) {
			a->err = err;
		}
	}

	return NULL;
}

/*
 * Threads standing in for those of a kernel each submit a read per round through
 * xnvme_aisio_io_group(), which wraps the queue, smaller than a round, in every round
 */
static int
group_on(struct xnvme_dev *dev)
{
	struct group_arg args[GROUP_NTHREADS];
	pthread_t threads[GROUP_NTHREADS];
	struct fixture f;
	int err, fails = 0;

	err = fixture_init(&f, dev, GROUP_NTHREADS, GROUP_NTHREADS * GROUP_ROUNDS);
	if (err) {
		return err;
	}
	if (pthread_barrier_init(&g_barrier, NULL, GROUP_NTHREADS)) {
		fixture_term(&f);
		return -ENOMEM;
	}
	for (uint32_t tid = 0; tid < GROUP_NTHREADS; ++tid) {
		args[tid] = (struct group_arg){.f = &f, .tid = tid};
		if (pthread_create(&threads[tid], NULL, group_run, &args[tid])) {
			xnvme_cli_pinf("FAILED: pthread_create()");
			exit(1);
		}
	}
	for (uint32_t tid = 0; tid < GROUP_NTHREADS; ++tid) {
		pthread_join(threads[tid], NULL);
		if (args[tid].err) {
			xnvme_cli_pinf("FAILED: thread(%u) err(%d)", tid, args[tid].err);
			fails += 1;
		}
	}
	pthread_barrier_destroy(&g_barrier);

	for (uint32_t slot = 0; slot < f.nslots && !fails; ++slot) {
		fails += expect("comparing with a synchronous read", fixture_check(&f, slot, slot),
				0);
	}
	fixture_term(&f);

	return fails ? -EIO : 0;
}

static int
test_find(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = NULL;
	int err;

	err = dev_open(cli, &dev);
	if (err) {
		return err;
	}
	err = find_on(dev);
	xnvme_dev_close(dev);

	return err;
}

static int
test_group(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = NULL;
	int err;

	err = dev_open(cli, &dev);
	if (err) {
		return err;
	}
	err = group_on(dev);
	xnvme_dev_close(dev);

	return err;
}

#define GPU_A 0x810000 // 0000:81:00.0
#define GPU_B 0x820000 // 0000:82:00.0

/* An external queue as xnvme_queue_get_info() describes one in the memory of GPU_A */
static void
info_in_gpu_a(struct xnvme_queue_info *info)
{
	struct xnvme_mem_info vram = {.kind = XNVME_MEM_KIND_DEVICE,
				      .owner = GPU_A,
				      .va = 0x7f0000000000,
				      .nbytes = 4096,
				      .dmabuf_fd = 7};

	*info = (struct xnvme_queue_info){
		.iface = XNVME_QUEUE_IFACE_NVME_PCIE, .capacity = 64, .external = 1};
	info->nvme.qid = 1;
	info->nvme.depth = 65;
	info->nvme.sqe_nbytes = 64;
	info->nvme.cqe_nbytes = 16;
	info->nvme.sqdb = 8;
	info->nvme.cqdb = 12;
	info->nvme.phase = 1;
	info->sq = vram;
	info->cq = vram;
	info->cq.va += 4096;
	info->doorbells = (struct xnvme_mem_info){.kind = XNVME_MEM_KIND_MMIO,
						  .owner = 0x30000,
						  .va = 0x7e0000001000,
						  .nbytes = 4096,
						  .dmabuf_fd = -1};
}

/* Leaves the stack below the caller filled with ones, where a callee's locals land next */
static __attribute__((noinline)) void
stack_dirty(void)
{
	volatile uint8_t junk[4096];

	for (size_t i = 0; i < sizeof(junk); ++i) {
		junk[i] = 0xFF;
	}
}

/* A thread of a group that has no command to submit, 'tid' past 'n'; touches no queue memory */
static __attribute__((noinline)) int
group_past_n(void)
{
	struct xnvme_aisio_queue queue = {0};
	struct xnvme_aisio_sqe sqe = {0};
	int err;

	if (pthread_barrier_init(&g_barrier, NULL, 1)) {
		return -ENOMEM;
	}
	err = xnvme_aisio_io_group(&queue, &sqe, 1, 1, TIMEOUT_NS);
	pthread_barrier_destroy(&g_barrier);

	return err;
}

/*
 * xnvme_aisio_queue_check() on descriptions an accelerator reaches and does not reach: memory of
 * its own, of another device with and without a dma-buf to import, host memory, and doorbells
 * with and without a mapping of its own; and xnvme_aisio_io_group() of a thread past the
 * threads that submit; no device needed
 */
static int
test_check(struct xnvme_cli *XNVME_UNUSED(cli))
{
	const uint32_t mmio = XNVME_AISIO_REACH_MMIO;
	struct xnvme_queue_info info;
	int fails = 0;

	info_in_gpu_a(&info);
	fails += expect("its own memory", xnvme_aisio_queue_check(&info, GPU_A, mmio), 0);
	fails += expect("another GPU's memory", xnvme_aisio_queue_check(&info, GPU_B, mmio),
			XNVME_AISIO_ENOTSUP);
	fails += expect("another GPU's memory, imported",
			xnvme_aisio_queue_check(&info, GPU_B, mmio | XNVME_AISIO_REACH_DMABUF), 0);
	fails += expect("at no PCI address", xnvme_aisio_queue_check(&info, 0, mmio),
			XNVME_AISIO_ENOTSUP);
	fails += expect("doorbells not mapped", xnvme_aisio_queue_check(&info, GPU_A, 0),
			XNVME_AISIO_ENOTSUP);
	fails += expect("doorbells without a dma-buf to import",
			xnvme_aisio_queue_check(&info, GPU_A, XNVME_AISIO_REACH_DMABUF),
			XNVME_AISIO_ENOTSUP);
	info.doorbells.dmabuf_fd = 9;
	fails += expect("doorbells imported",
			xnvme_aisio_queue_check(&info, GPU_A, XNVME_AISIO_REACH_DMABUF), 0);

	info_in_gpu_a(&info);
	info.cq.owner = 0;
	info.cq.dmabuf_fd = -1;
	fails += expect("device memory of no known owner, no dma-buf",
			xnvme_aisio_queue_check(&info, GPU_A, mmio | XNVME_AISIO_REACH_DMABUF),
			XNVME_AISIO_ENOTSUP);

	info_in_gpu_a(&info);
	info.sq.kind = XNVME_MEM_KIND_HOST;
	info.sq.owner = 0;
	info.sq.dmabuf_fd = -1;
	fails += expect("host memory", xnvme_aisio_queue_check(&info, GPU_A, mmio),
			XNVME_AISIO_ENOTSUP);
	fails += expect("host memory, mapped",
			xnvme_aisio_queue_check(&info, GPU_A, mmio | XNVME_AISIO_REACH_HOST), 0);
	info.sq.kind = XNVME_MEM_KIND_NONE;
	fails += expect("no memory",
			xnvme_aisio_queue_check(&info, GPU_A, mmio | XNVME_AISIO_REACH_HOST),
			XNVME_AISIO_ENOTSUP);

	info_in_gpu_a(&info);
	info.external = 0;
	fails += expect("a queue that is not external",
			xnvme_aisio_queue_check(&info, GPU_A, mmio), XNVME_AISIO_EINVAL);
	info_in_gpu_a(&info);
	info.iface = XNVME_QUEUE_IFACE_IO_URING;
	fails += expect("a queue of io_uring", xnvme_aisio_queue_check(&info, GPU_A, mmio),
			XNVME_AISIO_EINVAL);

	stack_dirty();
	fails += expect("xnvme_aisio_io_group() of a thread without a command", group_past_n(), 0);

	return fails ? -EIO : 0;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"check",
		"Decide from descriptions of queues whether an accelerator reaches them",
		"Decide with xnvme_aisio_queue_check() whether an accelerator reaches queues "
		"described in its own memory, another device's, host memory and doorbells it "
		"maps or imports; needs no device",
		test_check,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"find",
		"Find completions by command identifier, in the reverse order of submission",
		"Submit reads that fill an external queue from one thread, with xnvme_aisio.h "
		"compiled for the CPU, find their completions by command identifier in the "
		"reverse order of submission over passes that wrap the queue, and compare with "
		"sync reads",
		test_find,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"group",
		"Submit and reap from threads standing in for those of a kernel",
		"Submit a read from each of a group of threads per round with "
		"xnvme_aisio_io_group(), compiled for the CPU, on an external queue, and compare "
		"with sync reads",
		test_group,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test xnvme_aisio.h compiled for the CPU",
	.descr_short = "Test xnvme_aisio.h compiled for the CPU",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
