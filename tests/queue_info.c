// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Queues in memory the caller provides, from xnvme_queue_create(): external queues described by
 * xnvme_queue_get_info(), queues whose submission and completion queues the test placed, and
 * queues whose completions a thread of the test copies. The tests submit reads alone, so they
 * leave the namespace untouched.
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
#include <time.h>
#include <unistd.h>
#include <linux/udmabuf.h>
#include <xnvme_aisio/xnvme_aisio.h>
#ifdef XNVME_BE_UPCIE_CUDA_ENABLED
#include <cuda.h>
#endif
#ifdef XNVME_HIP_ENABLED
#include <hip/hip_runtime_api.h>
#endif

#define QD 64
#define ROUNDS 8
#define DEPTH (QD + 1)
#define SQ_NBYTES 8192 ///< DEPTH entries of 64 bytes take more than a page
#define CQ_NBYTES 4096
#define UDMABUF_NBYTES (2 * 1024 * 1024) ///< One hugepage of the default size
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
	// A hugepage keeps the queues physically contiguous, which a controller without an IOMMU
	// needs for a queue larger than a page
	mem->memfd = memfd_create("xnvme-test-queue-info", MFD_ALLOW_SEALING | MFD_HUGETLB);
	udev = open("/dev/udmabuf", O_RDWR);
	if ((udev < 0) || (mem->memfd < 0) || ftruncate(mem->memfd, UDMABUF_NBYTES) ||
	    fcntl(mem->memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		xnvme_cli_pinf("INFO: no udmabuf of a hugepage here, queues in a dma-buf not "
			       "checked");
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

	{
		struct xnvme_mem_info desc = {
			.kind = XNVME_MEM_KIND_HOST,
			.va = (uint64_t)(uintptr_t)mem->vaddr,
			.nbytes = UDMABUF_NBYTES,
			.dmabuf_fd = mem->fd,
		};

		err = xnvme_buf_register_dmabuf(dev, &desc);
	}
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

struct copier {
	struct xnvme_aisio_mirror mirror;
	atomic_int stop;
	uint64_t copied;
};

/* xnvme_aisio_mirror_copy() compiled for the CPU, standing in for a kernel on the device */
static void *
copier_run(void *arg)
{
	struct copier *c = arg;

	while (!atomic_load(&c->stop)) {
		c->copied += xnvme_aisio_mirror_copy(&c->mirror);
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
			struct xnvme_cmd_prep_nvm_read_args args = {.nsid = nsid,
								    .slba = slba0 + i};
			struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(queue);

			err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &args);
			if (!err) {
				err = xnvme_cmd_pass(ctx, got + i * lba, lba, NULL, 0);
			}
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
			struct xnvme_cmd_prep_nvm_read_args args = {.nsid = nsid,
								    .slba = slba0 + i};
			struct xnvme_cmd_ctx ctx = {0};

			xnvme_dev_get_cmd_ctx(dev, &ctx);

			err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
			if (!err) {
				err = xnvme_cmd_pass(&ctx, want + i * lba, lba, NULL, 0);
			}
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
 * each completion to the CPU's copy, otherwise the submission queue lies in 'mem' as well.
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
	} else {
		opts.sq = sq;
	}

	err = xnvme_queue_create(dev, &opts, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create()", err);
		queue = NULL;
		goto exit;
	}
	if (mirrored) {
		c.mirror.cq = (uintptr_t)cq;
		c.mirror.copy = (uintptr_t)mirror;
		c.mirror.depth = DEPTH;
		c.mirror.phase = 1;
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
mem_none(const struct xnvme_mem_info *mem)
{
	return !mem->kind && !mem->owner && !mem->va && !mem->nbytes && !mem->dmabuf_offset &&
	       (mem->dmabuf_fd == -1);
}

static int
info_check(const struct xnvme_queue_info *info, uint32_t capacity, uint8_t external)
{
	uint32_t stride = info->nvme.cqdb - info->nvme.sqdb;

	if ((info->iface != XNVME_QUEUE_IFACE_NVME_PCIE) || (info->capacity != capacity) ||
	    (info->external != external)) {
		xnvme_cli_pinf(
			"FAILED: iface(%u) capacity(%u) external(%u), expected capacity(%u)",
			info->iface, info->capacity, info->external, capacity);
		return 1;
	}
	if (!info->nvme.qid || (info->nvme.depth != capacity + 1) || (info->nvme.phase != 1) ||
	    (info->nvme.sqe_nbytes != 64) || (info->nvme.cqe_nbytes != 16) || info->nvme.rsvd[0] ||
	    info->nvme.rsvd[1]) {
		xnvme_cli_pinf("FAILED: qid(%u) depth(%u) phase(%u) sqe(%u) cqe(%u) for a "
			       "capacity of %u",
			       info->nvme.qid, info->nvme.depth, info->nvme.phase,
			       info->nvme.sqe_nbytes, info->nvme.cqe_nbytes, capacity);
		return 1;
	}
	if ((info->nvme.cqdb <= info->nvme.sqdb) || (stride & (stride - 1)) || (stride < 4) ||
	    (info->nvme.sqdb != 2 * info->nvme.qid * stride) || (info->nvme.cqdb + 4 > 4096)) {
		xnvme_cli_pinf("FAILED: qid(%u) has doorbells at sqdb(0x%x) cqdb(0x%x)",
			       info->nvme.qid, info->nvme.sqdb, info->nvme.cqdb);
		return 1;
	}
	/* CAP.MQES bounds the depth, CAP.DSTRD gives the doorbell stride, and the controller is
	 * ready (CSTS.RDY) and has not failed (CSTS.CFS) */
	if (((info->regs.cap & 0xFFFF) + 1 < info->nvme.depth) ||
	    (stride != 4U << ((info->regs.cap >> 32) & 0xF)) || (info->regs.vs < 0x10000) ||
	    !(info->regs.csts & 0x1) || (info->regs.csts & 0x2)) {
		xnvme_cli_pinf("FAILED: regs cap(0x%llx) vs(0x%x) csts(0x%x) for depth(%u) "
			       "stride(%u)",
			       (unsigned long long)info->regs.cap, info->regs.vs, info->regs.csts,
			       info->nvme.depth, stride);
		return 1;
	}
	if (!external) {
		if (!mem_none(&info->sq) || !mem_none(&info->cq) || !mem_none(&info->doorbells)) {
			xnvme_cli_pinf("FAILED: a queue xNVMe drives describes its memory");
			return 1;
		}
		return 0;
	}
	if ((info->sq.kind != XNVME_MEM_KIND_HOST) || (info->cq.kind != XNVME_MEM_KIND_HOST) ||
	    !info->sq.va || !info->cq.va || (info->sq.nbytes != (capacity + 1) * 64) ||
	    (info->cq.nbytes != (capacity + 1) * 16) || (info->sq.dmabuf_fd != -1) ||
	    (info->cq.dmabuf_fd != -1)) {
		xnvme_cli_pinf("FAILED: sq kind(%u) va(0x%llx) nbytes(%llu); cq kind(%u) "
			       "va(0x%llx) nbytes(%llu)",
			       info->sq.kind, (unsigned long long)info->sq.va,
			       (unsigned long long)info->sq.nbytes, info->cq.kind,
			       (unsigned long long)info->cq.va,
			       (unsigned long long)info->cq.nbytes);
		return 1;
	}
	if ((info->doorbells.kind != XNVME_MEM_KIND_MMIO) || !info->doorbells.owner ||
	    !info->doorbells.va || (info->doorbells.nbytes != 4096) ||
	    info->doorbells.dmabuf_offset) {
		xnvme_cli_pinf("FAILED: doorbells kind(%u) owner(0x%x) va(0x%llx) nbytes(%llu)",
			       info->doorbells.kind, info->doorbells.owner,
			       (unsigned long long)info->doorbells.va,
			       (unsigned long long)info->doorbells.nbytes);
		return 1;
	}
	if (info->doorbells.dmabuf_fd >= 0) {
		off_t size = lseek(info->doorbells.dmabuf_fd, 0, SEEK_END);

		if (size != (off_t)info->doorbells.nbytes) {
			xnvme_cli_pinf("FAILED: the doorbell dma-buf has %lld bytes",
				       (long long)size);
			return 1;
		}
	}

	return 0;
}

/* An external queue at 'sq' and 'cq', described into 'info' */
static int
external(struct xnvme_dev *dev, void *sq, void *cq, struct xnvme_queue **queue,
	 struct xnvme_queue_info *info)
{
	struct xnvme_queue_opts opts = {.capacity = QD, .external = true, .sq = sq, .cq = cq};
	int err;

	err = xnvme_queue_create(dev, &opts, queue);
	if (err) {
		*queue = NULL;
		return err;
	}
	err = xnvme_queue_get_info(*queue, info);
	if (err) {
		xnvme_cli_perr("xnvme_queue_get_info()", err);
		xnvme_queue_delete(*queue);
		*queue = NULL;
	}

	return err;
}

/**
 * Read the first logical block on an external queue with nothing but its 'info', as the program
 * that drives it would: write the entry, ring the tail doorbell, wait for the completion and ring
 * the head doorbell, then compare the data with a synchronous read
 */
static int
drive_read(struct xnvme_dev *dev, const struct xnvme_queue_info *info)
{
	volatile struct xnvme_spec_base_completion_queue_entry *cqe =
		(void *)(uintptr_t)info->cq.va;
	volatile uint32_t *sqtdbl = (void *)(uintptr_t)(info->doorbells.va + info->nvme.sqdb);
	volatile uint32_t *cqhdbl = (void *)(uintptr_t)(info->doorbells.va + info->nvme.cqdb);
	size_t nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	union xnvme_cmd_sqe *sqe = (void *)(uintptr_t)info->sq.va;
	struct xnvme_cmd_prep_nvm_read_args args = {.nsid = xnvme_dev_get_nsid(dev)};
	struct xnvme_cmd_ctx ctx = {0};
	char *got = NULL, *want = NULL;
	struct timespec start, now;
	uint64_t phys = 0;
	uint16_t status;
	int err;

	got = xnvme_buf_alloc(dev, nbytes);
	want = xnvme_buf_alloc(dev, nbytes);
	if (!got || !want) {
		err = -ENOMEM;
		goto exit;
	}
	memset(got, 0xa5, nbytes);

	err = xnvme_buf_vtophys(dev, got, &phys);
	if (err) {
		xnvme_cli_perr("xnvme_buf_vtophys()", err);
		goto exit;
	}
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_nvm_read()", err);
		goto exit;
	}
	ctx.cmd.common.dptr.prp1_prp2.prp1 = phys;
	ctx.cmd.common.cdw0 = xnvme_bits_set(
		ctx.cmd.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID, 0xbeef);
	memcpy(sqe, &ctx.cmd, sizeof(*sqe));

	atomic_thread_fence(memory_order_release);
	*sqtdbl = 1;

	clock_gettime(CLOCK_MONOTONIC, &start);
	while (!(cqe->status & 0x1)) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - start.tv_sec > 5) {
			xnvme_cli_pinf("FAILED: no completion within 5 seconds");
			err = -ETIMEDOUT;
			goto exit;
		}
	}
	atomic_thread_fence(memory_order_acquire);
	status = cqe->status;
	*cqhdbl = 1;
	if ((cqe->cid != 0xbeef) || (status & ~0x1)) {
		xnvme_cli_pinf("FAILED: completion cid(0x%x) status(0x%x)", cqe->cid, status);
		err = -EIO;
		goto exit;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, want, nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("reading synchronously", err ? err : -EIO);
		err = err ? err : -EIO;
		goto exit;
	}
	if (memcmp(got, want, nbytes)) {
		xnvme_cli_pinf("FAILED: the block read through the doorbells differs");
		err = -EIO;
	}

exit:
	xnvme_buf_free(dev, want);
	xnvme_buf_free(dev, got);

	return err;
}

/* Two external queues in 'mem', the calls xNVMe refuses on them, a read through one, and a
 * third after deleting both */
static int
external_pairs(struct xnvme_dev *dev, struct mem *mem, size_t cq_offset)
{
	struct xnvme_queue_info first = {0}, second = {0}, again = {0};
	struct xnvme_queue *q1 = NULL, *q2 = NULL, *q3 = NULL;
	char *sq = mem->vaddr, *cq = mem->vaddr + cq_offset;
	int err, fails = 0;

	xnvme_cli_pinf("External queues in %s", mem->name);
	memset(cq, 0, 2 * CQ_NBYTES);

	err = external(dev, sq, cq, &q1, &first);
	if (err) {
		xnvme_cli_perr("an external queue", err);
		return 1;
	}
	fails += info_check(&first, QD, 1);

	err = external(dev, sq + SQ_NBYTES, cq + CQ_NBYTES, &q2, &second);
	if (err) {
		xnvme_cli_perr("an external queue, the second", err);
		xnvme_queue_delete(q1);
		return fails + 1;
	}
	fails += info_check(&second, QD, 1);
	if (second.nvme.qid == first.nvme.qid) {
		xnvme_cli_pinf("FAILED: both queue pairs have qid(%u)", first.nvme.qid);
		fails += 1;
	}
	xnvme_cli_pinf("qid(%u) sqdb(0x%x) cqdb(0x%x); qid(%u) sqdb(0x%x) cqdb(0x%x); "
		       "doorbells dmabuf_fd(%d)",
		       first.nvme.qid, first.nvme.sqdb, first.nvme.cqdb, second.nvme.qid,
		       second.nvme.sqdb, second.nvme.cqdb, first.doorbells.dmabuf_fd);

	errno = 0;
	if (xnvme_queue_get_cmd_ctx(q1) || (errno != EPERM)) {
		xnvme_cli_pinf("FAILED: a command-context of an external queue; errno(%d)", errno);
		fails += 1;
	}
	fails += expect("poking an external queue", xnvme_queue_poke(q1, 0), -EPERM);
	fails += expect("draining an external queue", xnvme_queue_drain(q1), -EPERM);

	if ((first.sq.va != (uintptr_t)sq) || (first.cq.va != (uintptr_t)cq) ||
	    (first.doorbells.va != second.doorbells.va) ||
	    (second.cq.dmabuf_offset != first.cq.dmabuf_offset + (mem->fd >= 0 ? CQ_NBYTES : 0))) {
		xnvme_cli_pinf("FAILED: the queue memory or the doorbells of the two disagree");
		fails += 1;
	}
	if ((mem->fd >= 0) &&
	    ((first.sq.dmabuf_offset != 0) || (first.cq.dmabuf_offset != cq_offset))) {
		xnvme_cli_pinf("FAILED: sq dmabuf_offset(%llu) cq dmabuf_offset(%llu)",
			       (unsigned long long)first.sq.dmabuf_offset,
			       (unsigned long long)first.cq.dmabuf_offset);
		fails += 1;
	}
	fails += expect("a read through the doorbells", drive_read(dev, &first), 0);

	fails += expect("deleting the first", xnvme_queue_delete(q1), 0);
	fails += expect("deleting the second", xnvme_queue_delete(q2), 0);

	memset(cq, 0, CQ_NBYTES);
	err = external(dev, sq, cq, &q3, &again);
	if (err) {
		xnvme_cli_perr("an external queue after the deletes", err);
		return fails + 1;
	}
	if ((again.nvme.qid != first.nvme.qid) && (again.nvme.qid != second.nvme.qid)) {
		xnvme_cli_pinf("FAILED: qid(%u) after deleting qid(%u) and qid(%u)",
			       again.nvme.qid, first.nvme.qid, second.nvme.qid);
		fails += 1;
	}
	fails += expect("a read through the third", drive_read(dev, &again), 0);
	fails += expect("deleting it", xnvme_queue_delete(q3), 0);

	return fails;
}

static int
test_create(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_queue_opts opts = {.capacity = QD, .external = true};
	struct xnvme_queue_info info = {0};
	struct xnvme_queue *queue = NULL;
	struct mem mem = {.memfd = -1, .fd = -1};
	size_t align = 4096, host_nbytes;
	void *host = NULL;
	void *heap_alloc;
	char *heap;
	int err, fails = 0;

	heap_alloc = xnvme_buf_alloc(dev, 2 * (SQ_NBYTES + CQ_NBYTES) + 4096);
	heap = (char *)(((uintptr_t)heap_alloc + 4095) & ~(uintptr_t)4095);
	if (!heap_alloc) {
		xnvme_cli_pinf("FAILED: xnvme_buf_alloc()");
		return -ENOMEM;
	}

	opts.sq = heap;
	fails += expect("external without a completion queue",
			xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.cq = heap + 2 * SQ_NBYTES;
	opts.cq_mirror = heap + 2 * SQ_NBYTES;
	fails += expect("external with a mirror", xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.cq_mirror = NULL;
	opts.capacity = 0;
	fails += expect("a capacity of 0", xnvme_queue_create(dev, &opts, &queue), -EINVAL);
	opts.capacity = QD;
	opts.sq = heap + 64;
	fails += expect("a submission queue off a page boundary",
			xnvme_queue_create(dev, &opts, &queue), -EINVAL);

	opts = (struct xnvme_queue_opts){.capacity = 8, .reap = true};
	err = xnvme_queue_create(dev, &opts, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create(), a queue xNVMe drives", err);
		fails += 1;
	} else {
		fails += expect("describing a queue xNVMe drives",
				xnvme_queue_get_info(queue, &info), 0);
		fails += info_check(&info, 8, 0);
		if (!info.reap || info.iopoll || info.sqpoll) {
			xnvme_cli_pinf("FAILED: reap(%u) iopoll(%u) sqpoll(%u)", info.reap,
				       info.iopoll, info.sqpoll);
			fails += 1;
		}
		fails += expect("deleting it", xnvme_queue_delete(queue), 0);
	}

	if (cli->args.homi_id) {
		/* The server names a queue in its heap by the allocation it lies in */
		err = external(dev, heap, heap + 2 * SQ_NBYTES, &queue, &info);
		fails += expect("an external queue in the heap of a served controller", err, 0);
		if (!err) {
			xnvme_queue_delete(queue);
		}
	} else {
		mem = (struct mem){
			.name = "xnvme_buf_alloc()", .vaddr = heap, .memfd = -1, .fd = -1};
		fails += external_pairs(dev, &mem, 2 * SQ_NBYTES);

		err = xnvme_buf_get_alignment(dev, &align);
		// xnvme_buf_register() takes whole units of the alignment, above 4096 on some
		// backends
		host_nbytes = align > 4096 ? align : 4096;
		if (err || posix_memalign(&host, host_nbytes, host_nbytes)) {
			xnvme_cli_pinf("FAILED: memory for the unregistered case");
			fails += 1;
			host = NULL;
		}
		if (host) {
			err = external(dev, heap, host, &queue, &info);
			fails += expect("an unregistered completion queue", err, -EINVAL);
			err = xnvme_buf_register(dev, host, host_nbytes);
			if (err) {
				xnvme_cli_pinf("INFO: memory is not registered here; err(%d), a "
					       "completion queue in it not checked",
					       err);
			} else {
				memset(host, 0, host_nbytes);
				err = external(dev, heap, host, &queue, &info);
				fails += expect("a registered completion queue", err, 0);
				if (!err) {
					fails += info_check(&info, QD, 1);
					fails += expect("a read with it", drive_read(dev, &info),
							0);
					fails += expect("deleting it", xnvme_queue_delete(queue),
							0);
				}
				fails += expect("xnvme_buf_unregister()",
						xnvme_buf_unregister(dev, host), 0);
			}
			free(host);
		}
	}

	if (mem_udmabuf(dev, &mem)) {
		fails += external_pairs(dev, &mem, 2 * SQ_NBYTES);
		mem_release(dev, &mem);
	}

	xnvme_buf_free(dev, heap_alloc);

	return fails ? -EIO : 0;
}

#ifdef XNVME_BE_UPCIE_CUDA_ENABLED
static int
cuda_present(void)
{
	CUcontext ctx;
	CUdevice cudev;
	int ndevs = 0;

	return (cuInit(0) == CUDA_SUCCESS) && (cuDeviceGetCount(&ndevs) == CUDA_SUCCESS) &&
	       ndevs && (cuDeviceGet(&cudev, 0) == CUDA_SUCCESS) &&
	       (cuDevicePrimaryCtxRetain(&ctx, cudev) == CUDA_SUCCESS) &&
	       (cuCtxSetCurrent(ctx) == CUDA_SUCCESS);
}

static int
cuda_register(void *page, size_t nbytes)
{
	return cuMemHostRegister(page, nbytes, CU_MEMHOSTREGISTER_IOMEMORY) == CUDA_SUCCESS;
}

static void
cuda_unregister(void *page)
{
	cuMemHostUnregister(page);
}
#endif

#ifdef XNVME_HIP_ENABLED
static int
hip_present(void)
{
	int ndevs = 0;

	return (hipGetDeviceCount(&ndevs) == hipSuccess) && ndevs;
}

static int
hip_register(void *page, size_t nbytes)
{
	if (hipHostRegister(page, nbytes, hipHostRegisterIoMemory) != hipSuccess) {
		(void)hipGetLastError();
		return 0;
	}

	return 1;
}

static void
hip_unregister(void *page)
{
	hipHostUnregister(page);
}
#endif

struct gpu_runtime {
	const char *name;
	int (*present)(void);
	int (*reg)(void *page, size_t nbytes); ///< 1 when the runtime took the page as I/O memory
	void (*unreg)(void *page);
};

static const struct gpu_runtime g_runtimes[] = {
#ifdef XNVME_BE_UPCIE_CUDA_ENABLED
	{"CUDA", cuda_present, cuda_register, cuda_unregister},
#endif
#ifdef XNVME_HIP_ENABLED
	{"HIP", hip_present, hip_register, hip_unregister},
#endif
	{NULL, NULL, NULL, NULL},
};

/*
 * Register the page of doorbells of an external queue with each GPU runtime that has a device, as
 * a program that drives the queue from a GPU does, right after xnvme_queue_get_info() and before
 * anything else touches the page. A runtime that refuses the page, and takes it once the test has
 * read from it, refuses it since the page was not mapped; one that refuses it both times takes no
 * BAR of another device.
 */
static int
test_doorbells(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	int ran = 0, fails = 0;

	for (const struct gpu_runtime *rt = g_runtimes; rt->name; ++rt) {
		struct xnvme_queue_info info = {0};
		struct xnvme_queue *queue = NULL;
		struct mem mem = {.memfd = -1, .fd = -1};
		void *heap_alloc = NULL;
		volatile uint32_t *page;
		int err;

		if (!rt->present()) {
			xnvme_cli_pinf("SKIPPED: no %s device", rt->name);
			continue;
		}

		if (cli->args.homi_id) {
			// A server places queues in a dma-buf registered through it
			if (!mem_udmabuf(dev, &mem)) {
				xnvme_cli_pinf("SKIPPED: no udmabuf for the queues of a served "
					       "controller");
				return 0;
			}
			err = external(dev, mem.vaddr, (char *)mem.vaddr + 2 * SQ_NBYTES, &queue,
				       &info);
		} else {
			char *heap;

			heap_alloc = xnvme_buf_alloc(dev, SQ_NBYTES + CQ_NBYTES + 4096);
			if (!heap_alloc) {
				return -ENOMEM;
			}
			heap = (char *)(((uintptr_t)heap_alloc + 4095) & ~(uintptr_t)4095);
			err = external(dev, heap, heap + SQ_NBYTES, &queue, &info);
		}
		if (err) {
			xnvme_cli_perr("an external queue", err);
			fails += 1;
		} else {
			ran += 1;
			page = (volatile uint32_t *)(uintptr_t)info.doorbells.va;
			if (rt->reg((void *)page, info.doorbells.nbytes)) {
				xnvme_cli_pinf("%s registered the page of doorbells", rt->name);
				rt->unreg((void *)page);
			} else {
				(void)page[info.nvme.sqdb / 4];
				if (rt->reg((void *)page, info.doorbells.nbytes)) {
					xnvme_cli_pinf(
						"FAILED: %s took the page of doorbells only "
						"once the test had read from it; "
						"xnvme_queue_get_info() left it unmapped",
						rt->name);
					rt->unreg((void *)page);
					fails += 1;
				} else {
					xnvme_cli_pinf(
						"SKIPPED: %s takes no BAR of another device "
						"here",
						rt->name);
				}
			}
			xnvme_queue_delete(queue);
		}

		if (mem.vaddr) {
			mem_release(dev, &mem);
		}
		xnvme_buf_free(dev, heap_alloc);
	}
	if (!ran && !fails) {
		xnvme_cli_pinf("SKIPPED: no GPU runtime with a device");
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
/**
 * A controller opened with 'homi_owner', as 'xnvme homi serve' opens its controllers, takes an
 * admin command and a read on its sync queue, and returns -ENOTSUP for a queue and for memory to
 * register. The controller the command line opened is closed first, since the owner takes it.
 */
static int
test_owner(struct xnvme_cli *cli)
{
	struct xnvme_cmd_prep_adm_identify_args idfy = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE,
	};
	struct xnvme_opts opts = {0};
	struct xnvme_queue *queue = NULL;
	struct xnvme_cmd_ctx ctx = {0};
	struct xnvme_dev *dev = NULL;
	void *buf = NULL, *host = NULL;
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}
	xnvme_dev_close(cli->args.dev);
	cli->args.dev = NULL;

	opts.homi_owner = 1;
	err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri(homi_owner)", err);
		return err;
	}

	buf = xnvme_buf_alloc(dev, 4096);
	if (!buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &idfy);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, buf, 4096, NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: Identify Controller as the owner; err(%d)", err);
		err = err ? err : -EIO;
		goto exit;
	}
	{
		struct xnvme_cmd_prep_nvm_read_args read = {
			.nsid = xnvme_dev_get_nsid(dev),
			.slba = 0,
			.nlb = 0,
		};

		xnvme_dev_get_cmd_ctx(dev, &ctx);
		err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &read);
		err = err ? err
			  : xnvme_cmd_pass(&ctx, buf, xnvme_dev_get_geo(dev)->lba_nbytes, NULL, 0);
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			xnvme_cli_pinf("FAILED: a read on the sync queue as the owner; err(%d)",
				       err);
			err = err ? err : -EIO;
			goto exit;
		}
	}

	err = xnvme_queue_init(dev, QD, 0, &queue);
	if (err != -ENOTSUP) {
		xnvme_cli_pinf("FAILED: xnvme_queue_init() as the owner; err(%d), want -ENOTSUP",
			       err);
		err = -EIO;
		goto exit;
	}
	queue = NULL;

	host = aligned_alloc(1 << 21, 1 << 21);
	if (!host) {
		err = -ENOMEM;
		goto exit;
	}
	err = xnvme_buf_register(dev, host, 1 << 21);
	if (err != -ENOTSUP) {
		xnvme_cli_pinf("FAILED: xnvme_buf_register() as the owner; err(%d), want -ENOTSUP",
			       err);
		if (!err) {
			xnvme_buf_unregister(dev, host);
		}
		err = -EIO;
		goto exit;
	}
	err = 0;
	xnvme_cli_pinf("LGTM: the owner sends admin commands and reads on its sync queue, and "
		       "gets -ENOTSUP for a queue and for memory to register");

exit:
	if (queue) {
		xnvme_queue_term(queue);
	}
	free(host);
	if (buf) {
		xnvme_buf_free(dev, buf);
	}
	xnvme_dev_close(dev);

	return err;
}

/**
 * A device opened for another server than the runtime of this process was set up for returns
 * -EINVAL, rather than reaching the controller through the runtime it has
 */
static int
test_homi_id(struct xnvme_cli *cli)
{
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}

	opts.homi_id += 1;
	err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err != -EINVAL) {
		xnvme_cli_pinf("FAILED: opened with homi_id(%u) beside homi_id(%u); err(%d)",
			       opts.homi_id, opts.homi_id - 1, err);
		if (!err) {
			xnvme_dev_close(dev);
		}
		return err ? err : -EIO;
	}
	xnvme_cli_pinf("PASSED: homi_id(%u) beside homi_id(%u) returns -EINVAL", opts.homi_id,
		       opts.homi_id - 1);

	return 0;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"homi-id",
		"Expect -EINVAL for a device opened for another server",
		"Open the device a second time with a homi_id one above the first: the open "
		"returns -EINVAL, as the runtime of the process was set up for the first",
		test_homi_id,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"owner",
		"Expect -ENOTSUP for a queue and for memory to register on an owned controller",
		"Open the controller with 'homi_owner', as 'xnvme homi serve' does: an admin "
		"command and a read on the sync queue complete, and a queue and memory to "
		"register return -ENOTSUP",
		test_owner,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"create",
		"Create and delete external queues in memory the caller provides",
		"Create and delete external queues in memory from xnvme_buf_alloc(), in memory "
		"registered with xnvme_buf_register() and in a registered udmabuf, check their "
		"description from xnvme_queue_get_info(), read a block through their doorbells, "
		"and check the errors for options that do not fit",
		test_create,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
	{
		"doorbells",
		"Register the page of doorbells of an external queue with a GPU runtime",
		"Create an external queue, in a registered udmabuf when served, describe it with "
		"xnvme_queue_get_info() and register its page of doorbells as I/O memory with "
		"cuMemHostRegister() and hipHostRegister(), as a program that drives the queue "
		"from a GPU does; skipped for a runtime without a device, and where the runtime "
		"takes no BAR of another device",
		test_doorbells,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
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
