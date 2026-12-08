// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Queues in memory the caller provides: external queues from xnvme_queue_create() described by
 * xnvme_queue_get_info(), and queues whose completions a thread of the test copies. The tests
 * submit reads alone, so they leave the namespace untouched.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // memfd_create() and the file seals
#endif
#include <errno.h>
#include <fcntl.h>
#include <libxnvme.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/udmabuf.h>
#include <xnvme_aisio/xnvme_aisio.h>

#define CAPACITY 64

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
		xnvme_cli_pinf(
			"FAILED: qid(%u) depth(%u) phase(%u) sqe(%u) cqe(%u) for a capacity "
			"of %u",
			info->nvme.qid, info->nvme.depth, info->nvme.phase, info->nvme.sqe_nbytes,
			info->nvme.cqe_nbytes, capacity);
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
	if (((info->sq.kind != XNVME_MEM_KIND_HOST) && (info->sq.kind != XNVME_MEM_KIND_DEVICE)) ||
	    ((info->cq.kind != XNVME_MEM_KIND_HOST) && (info->cq.kind != XNVME_MEM_KIND_DEVICE)) ||
	    !info->sq.va || !info->cq.va || (info->sq.nbytes != (capacity + 1) * 64) ||
	    (info->cq.nbytes != (capacity + 1) * 16)) {
		xnvme_cli_pinf(
			"FAILED: sq kind(%u) va(0x%llx) nbytes(%llu); cq kind(%u) va(0x%llx) "
			"nbytes(%llu)",
			info->sq.kind, (unsigned long long)info->sq.va,
			(unsigned long long)info->sq.nbytes, info->cq.kind,
			(unsigned long long)info->cq.va, (unsigned long long)info->cq.nbytes);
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

	return 0;
}

/* An external queue at 'sq' and 'cq', described into 'info' */
static int
external(struct xnvme_dev *dev, void *sq, void *cq, struct xnvme_queue **queue,
	 struct xnvme_queue_info *info)
{
	struct xnvme_queue_opts opts = {
		.capacity = CAPACITY, .external = true, .sq = sq, .cq = cq};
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
	struct xnvme_cmd_prep_nvm_read_args rd = {.nsid = xnvme_dev_get_nsid(dev), .slba = 0};
	volatile struct xnvme_spec_base_completion_queue_entry *cqe =
		(void *)(uintptr_t)info->cq.va;
	volatile uint32_t *sqtdbl = (void *)(uintptr_t)(info->doorbells.va + info->nvme.sqdb);
	volatile uint32_t *cqhdbl = (void *)(uintptr_t)(info->doorbells.va + info->nvme.cqdb);
	size_t nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	union xnvme_cmd_sqe *sqe = (void *)(uintptr_t)info->sq.va;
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

	err = xnvme_cmd_prep_nvm_read(sqe, &rd);
	err = err ? err : xnvme_buf_vtophys(dev, got, &phys);
	if (err) {
		xnvme_cli_perr("preparing the read", err);
		goto exit;
	}
	sqe->common.dptr.prp1_prp2.prp1 = phys;
	sqe->cdw[0] = (sqe->cdw[0] & 0xffff) | (0xbeefU << 16);

	atomic_thread_fence(memory_order_release);
	*sqtdbl = 1;

	clock_gettime(CLOCK_MONOTONIC, &start);
	while (!(cqe->status & XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P)) {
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
	if ((cqe->cid != 0xbeef) || (status & ~XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P)) {
		xnvme_cli_pinf("FAILED: completion cid(0x%x) status(0x%x)", cqe->cid, status);
		err = -EIO;
		goto exit;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
	err = err ? err : xnvme_cmd_pass(&ctx, want, nbytes, NULL, 0);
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

#define UDMABUF_NBYTES (64 * 1024)
#define UDMABUF_CQ_OFFSET 8192

/**
 * An external queue whose completion queue lies in a registered udmabuf: the description gives
 * host memory, the dma-buf and the queue's offset in it, and a read goes through it. A description
 * of the udmabuf as anything but all of it in host memory returns -EINVAL. Returns 0 without
 * checking where udmabuf or its registration is not available.
 */
static int
check_dmabuf_cq(struct xnvme_dev *dev, void *sq)
{
	struct udmabuf_create create = {0};
	struct xnvme_mem_info mem, bad;
	struct xnvme_queue_info info = {0};
	struct xnvme_queue *queue = NULL;
	int memfd = -1, fd = -1, udev, err, fails = 0;
	void *vaddr = MAP_FAILED;
	char *cq;

	udev = open("/dev/udmabuf", O_RDWR);
	memfd = memfd_create("xnvme-test-queue-info", MFD_ALLOW_SEALING);
	if ((udev < 0) || (memfd < 0) || ftruncate(memfd, UDMABUF_NBYTES) ||
	    fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		xnvme_cli_pinf(
			"INFO: no udmabuf here, a completion queue in a dma-buf not checked");
		goto exit;
	}
	vaddr = mmap(NULL, UDMABUF_NBYTES, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	create.memfd = memfd;
	create.size = UDMABUF_NBYTES;
	fd = vaddr == MAP_FAILED ? -1 : ioctl(udev, UDMABUF_CREATE, &create);
	if (fd < 0) {
		xnvme_cli_pinf("FAILED: a udmabuf of a memfd; errno(%d)", errno);
		fails += 1;
		goto exit;
	}
	cq = (char *)vaddr + UDMABUF_CQ_OFFSET;

	mem = (struct xnvme_mem_info){
		.kind = XNVME_MEM_KIND_HOST,
		.va = (uintptr_t)vaddr,
		.nbytes = UDMABUF_NBYTES,
		.dmabuf_fd = fd,
	};
	err = xnvme_buf_register_dmabuf(dev, &mem);
	if ((err == -ENOTSUP) || (err == -ENOSYS)) {
		xnvme_cli_pinf("INFO: a udmabuf is not registered here; err(%d), not checked",
			       err);
		goto exit;
	} else if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		fails += 1;
		goto exit;
	}

	memset(cq, 0, 4096);
	err = external(dev, sq, cq, &queue, &info);
	if (err) {
		xnvme_cli_perr("an external queue with its completion queue in a dma-buf", err);
		fails += 1;
	} else {
		fails += info_check(&info, CAPACITY, 1);
		if ((info.cq.kind != XNVME_MEM_KIND_HOST) || info.cq.owner ||
		    (info.cq.va != (uintptr_t)cq) ||
		    (info.cq.dmabuf_offset != UDMABUF_CQ_OFFSET) || (info.cq.dmabuf_fd < 0) ||
		    (lseek(info.cq.dmabuf_fd, 0, SEEK_END) != UDMABUF_NBYTES)) {
			xnvme_cli_pinf("FAILED: cq kind(%u) owner(0x%x) dmabuf_offset(%llu) "
				       "dmabuf_fd(%d)",
				       info.cq.kind, info.cq.owner,
				       (unsigned long long)info.cq.dmabuf_offset,
				       info.cq.dmabuf_fd);
			fails += 1;
		}
		fails += expect("a read with the completion queue in a dma-buf",
				drive_read(dev, &info), 0);
		fails += expect("deleting it", xnvme_queue_delete(queue), 0);
	}

	fails += expect("registering it again", xnvme_buf_register_dmabuf(dev, &mem), 0);
	fails += expect("unregistering the second registration", xnvme_buf_unregister(dev, vaddr),
			0);

	bad = mem;
	bad.kind = XNVME_MEM_KIND_DEVICE;
	fails += expect("a udmabuf as device memory", xnvme_buf_register_dmabuf(dev, &bad),
			-EINVAL);
	bad = mem;
	bad.owner = 0x10000;
	fails +=
		expect("host memory with an owner", xnvme_buf_register_dmabuf(dev, &bad), -EINVAL);
	bad = mem;
	bad.kind = XNVME_MEM_KIND_MMIO;
	fails += expect("a kind other than HOST and DEVICE", xnvme_buf_register_dmabuf(dev, &bad),
			-EINVAL);
	bad = mem;
	bad.nbytes = UDMABUF_NBYTES / 2;
	fails += expect("a part of the dma-buf", xnvme_buf_register_dmabuf(dev, &bad), -EINVAL);
	bad = mem;
	bad.dmabuf_offset = 4096;
	fails += expect("an offset into the dma-buf", xnvme_buf_register_dmabuf(dev, &bad),
			-EINVAL);
	bad = mem;
	bad.rsvd[2] = 1;
	fails += expect("a reserved field set", xnvme_buf_register_dmabuf(dev, &bad), -EINVAL);

	fails += expect("unregistering the udmabuf", xnvme_buf_unregister(dev, vaddr), 0);

exit:
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, UDMABUF_NBYTES);
	}
	if (fd >= 0) {
		close(fd);
	}
	if (memfd >= 0) {
		close(memfd);
	}
	if (udev >= 0) {
		close(udev);
	}

	return fails;
}

static int
test_create(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_queue_info first = {0}, second = {0}, again = {0}, other = {0};
	struct xnvme_queue *q1 = NULL, *q2 = NULL, *q3 = NULL, *plain = NULL;
	struct xnvme_queue_opts opts = {.capacity = CAPACITY, .external = true};
	size_t align = 4096, host_nbytes;
	void *sq = NULL, *cq = NULL, *host = NULL;
	int err, fails = 0;

	sq = xnvme_buf_alloc(dev, 8192 * 2);
	cq = xnvme_buf_alloc(dev, 4096 * 2);
	if (!sq || !cq) {
		xnvme_cli_pinf("FAILED: xnvme_buf_alloc()");
		err = -ENOMEM;
		goto exit;
	}
	memset(cq, 0, 4096 * 2);

	opts.sq = sq;
	fails += expect("external without a completion queue", xnvme_queue_create(dev, &opts, &q1),
			-EINVAL);
	opts.cq = cq;
	opts.cq_mirror = cq;
	fails += expect("external with a mirror", xnvme_queue_create(dev, &opts, &q1), -EINVAL);
	opts.cq_mirror = NULL;
	opts.capacity = 0;
	fails += expect("a capacity of 0", xnvme_queue_create(dev, &opts, &q1), -EINVAL);
	opts.capacity = CAPACITY;
	opts.sq = (char *)sq + 64;
	fails += expect("a submission queue off a page boundary",
			xnvme_queue_create(dev, &opts, &q1), -EINVAL);

	err = xnvme_buf_get_alignment(dev, &align);
	// xnvme_buf_register() takes whole units of the alignment, above 4096 on some backends
	host_nbytes = align > 4096 ? align : 4096;
	if (err || posix_memalign(&host, host_nbytes, host_nbytes)) {
		xnvme_cli_pinf("FAILED: memory for the unregistered case");
		err = err ? err : -ENOMEM;
		goto exit;
	}
	opts.sq = sq;
	opts.cq = host;
	fails += expect("an unregistered completion queue", xnvme_queue_create(dev, &opts, &q1),
			-EINVAL);

	err = external(dev, sq, cq, &q1, &first);
	if (err) {
		xnvme_cli_perr("an external queue", err);
		goto exit;
	}
	fails += info_check(&first, CAPACITY, 1);

	err = external(dev, (char *)sq + 8192, (char *)cq + 4096, &q2, &second);
	if (err) {
		xnvme_cli_perr("an external queue, the second", err);
		goto exit;
	}
	fails += info_check(&second, CAPACITY, 1);
	if (second.nvme.qid == first.nvme.qid) {
		xnvme_cli_pinf("FAILED: both queue pairs have qid(%u)", first.nvme.qid);
		fails += 1;
	}
	xnvme_cli_pinf("qid(%u) sqdb(0x%x) cqdb(0x%x); qid(%u) sqdb(0x%x) cqdb(0x%x)",
		       first.nvme.qid, first.nvme.sqdb, first.nvme.cqdb, second.nvme.qid,
		       second.nvme.sqdb, second.nvme.cqdb);

	errno = 0;
	if (xnvme_queue_get_cmd_ctx(q1) || (errno != EPERM)) {
		xnvme_cli_pinf("FAILED: a command-context of an external queue; errno(%d)", errno);
		fails += 1;
	}
	fails += expect("poking an external queue", xnvme_queue_poke(q1, 0), -EPERM);
	fails += expect("draining an external queue", xnvme_queue_drain(q1), -EPERM);

	if ((first.sq.va != (uintptr_t)sq) || (first.cq.va != (uintptr_t)cq) ||
	    (first.sq.kind != XNVME_MEM_KIND_HOST) || (first.cq.kind != XNVME_MEM_KIND_HOST) ||
	    (first.sq.dmabuf_fd != -1) || (first.doorbells.va != second.doorbells.va)) {
		xnvme_cli_pinf("FAILED: the queue memory or the doorbells of the two disagree");
		fails += 1;
	}
	fails += expect("a read through the doorbells", drive_read(dev, &first), 0);

	if (first.doorbells.dmabuf_fd < 0) {
		xnvme_cli_pinf("INFO: the doorbells are not exported here, not checked");
	} else {
		off_t size = lseek(first.doorbells.dmabuf_fd, 0, SEEK_END);

		void *range = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (size != (off_t)first.doorbells.nbytes) {
			xnvme_cli_pinf("FAILED: the doorbell dma-buf has %lld bytes",
				       (long long)size);
			fails += 1;
		}
		/* vfio-pci exports the memory of a device, never host memory */
		if (range != MAP_FAILED) {
			struct xnvme_mem_info mem = {
				.kind = XNVME_MEM_KIND_HOST,
				.va = (uintptr_t)range,
				.nbytes = (uint64_t)size,
				.dmabuf_fd = first.doorbells.dmabuf_fd,
			};

			err = xnvme_buf_register_dmabuf(dev, &mem);
			fails += expect("a vfio-pci dma-buf registered as host memory", err,
					-EINVAL);
			if (!err) {
				xnvme_buf_unregister(dev, range);
			}
			munmap(range, 4096);
		}
	}

	opts = (struct xnvme_queue_opts){.capacity = 8};
	err = xnvme_queue_create(dev, &opts, &plain);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create(), a queue xNVMe drives", err);
		goto exit;
	}
	err = xnvme_queue_get_info(plain, &other);
	fails += expect("describing a queue xNVMe drives", err, 0);
	if (!err) {
		fails += info_check(&other, 8, 0);
	}

	fails += expect("deleting it", xnvme_queue_delete(plain), 0);

	fails += expect("deleting the first", xnvme_queue_delete(q1), 0);
	q1 = NULL;
	fails += expect("deleting the second", xnvme_queue_delete(q2), 0);
	q2 = NULL;

	memset(cq, 0, 4096);
	err = external(dev, sq, cq, &q3, &again);
	if (err) {
		xnvme_cli_perr("an external queue after the deletes", err);
		goto exit;
	}
	if ((again.nvme.qid != first.nvme.qid) && (again.nvme.qid != second.nvme.qid)) {
		xnvme_cli_pinf("FAILED: qid(%u) after deleting qid(%u) and qid(%u)",
			       again.nvme.qid, first.nvme.qid, second.nvme.qid);
		fails += 1;
	}
	fails += expect("deleting it", xnvme_queue_delete(q3), 0);
	q3 = NULL;

	memset(sq, 0, 8192);
	fails += check_dmabuf_cq(dev, sq);

	err = xnvme_buf_register(dev, host, host_nbytes);
	if ((err == -ENOSYS) || (err == -ENOTSUP)) {
		xnvme_cli_pinf("INFO: this memory is not registered here, not checked");
	} else if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		fails += 1;
	} else {
		memset(host, 0, host_nbytes);
		err = external(dev, sq, host, &q3, &again);
		fails += expect("a registered completion queue", err, 0);
		if (!err) {
			fails += info_check(&again, CAPACITY, 1);
			fails += expect("deleting it", xnvme_queue_delete(q3), 0);
			q3 = NULL;
		}
		fails += expect("xnvme_buf_unregister()", xnvme_buf_unregister(dev, host), 0);
	}

	err = fails ? -EIO : 0;

exit:
	if (q1) {
		xnvme_queue_delete(q1);
	}
	if (q2) {
		xnvme_queue_delete(q2);
	}
	free(host);
	xnvme_buf_free(dev, cq);
	xnvme_buf_free(dev, sq);

	return err;
}

#define MIRROR_QD 64
#define MIRROR_ROUNDS 8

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
	struct copier c = {.mirror = {.depth = MIRROR_QD + 1, .phase = 1}};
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
		c.mirror.cq = (uintptr_t)cq;
		c.mirror.copy = (uintptr_t)mirror;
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

	err = xnvme_queue_init(dev, CAPACITY, 0, &queue);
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
		"Create and delete external queues in memory the caller provides, check their "
		"info, read a block through their doorbells with a completion queue in host "
		"memory "
		"and in a udmabuf, check the doorbell dma-buf and the errors for memory that does "
		"not fit",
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
