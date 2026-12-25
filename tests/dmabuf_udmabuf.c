// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * I/O through a dma-buf that udmabuf exports of a memfd; writes the first bytes of the namespace.
 * On upcie, needs the dmabuf_import and iommu_map_pa modules where IOMMU_IOAS_MAP_FILE fails.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // memfd_create() and the file seals
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <linux/udmabuf.h>
#include <libxnvme.h>

#define NBYTES (1UL << 20)

static uint64_t
min_u64(uint64_t a, uint64_t b)
{
	return a < b ? a : b;
}

/** The complement of expected into buf, so a read into buf that transfers nothing differs */
/* Register a dma-buf of udmabuf, which holds host memory, at 'vaddr' */
static int
register_udmabuf(struct xnvme_dev *dev, int fd, void *vaddr)
{
	struct xnvme_mem_info mem = {
		.kind = XNVME_MEM_KIND_HOST,
		.va = (uintptr_t)vaddr,
		.dmabuf_fd = fd,
	};
	off_t size = lseek(fd, 0, SEEK_END);

	mem.nbytes = size < 0 ? 0 : (uint64_t)size;

	return xnvme_buf_register_dmabuf(dev, &mem);
}

static void
fill_complement(void *buf, const char *expected, size_t nbytes)
{
	for (size_t i = 0; i < nbytes; ++i) {
		((char *)buf)[i] = (char)~expected[i];
	}
}

/** mfd_flags is added to the flags of memfd_create(), such as MFD_HUGETLB */
static int
udmabuf_create_flags(uint64_t nbytes, unsigned int mfd_flags, int *memfd, void **vaddr)
{
	struct udmabuf_create create = {0};
	int dev, fd, err;

	*memfd = memfd_create("xnvme-test-udmabuf", MFD_ALLOW_SEALING | mfd_flags);
	if (*memfd < 0) {
		return -errno;
	}
	if (ftruncate(*memfd, nbytes) || fcntl(*memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		return -errno;
	}
	*vaddr = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, *memfd, 0);
	if (*vaddr == MAP_FAILED) {
		return -errno;
	}

	dev = open("/dev/udmabuf", O_RDWR);
	if (dev < 0) {
		err = -errno;
		xnvme_cli_perr("open(/dev/udmabuf)", err);
		return err;
	}
	create.memfd = *memfd;
	create.offset = 0;
	create.size = nbytes;
	fd = ioctl(dev, UDMABUF_CREATE, &create);
	err = fd < 0 ? -errno : 0;
	close(dev);
	if (err) {
		xnvme_cli_perr("UDMABUF_CREATE", err);
		return err;
	}

	return fd;
}

static int
udmabuf_create(uint64_t nbytes, int *memfd, void **vaddr)
{
	return udmabuf_create_flags(nbytes, 0, memfd, vaddr);
}

/** A dma-buf of udmabuf over the pages `pages` of memfd, mapped at *vaddr */
static int
udmabuf_create_pages(int memfd, const uint32_t *pages, uint32_t npages, void **vaddr)
{
	size_t psize = (size_t)sysconf(_SC_PAGESIZE);
	struct udmabuf_create_list *list;
	int dev, fd, err;

	list = calloc(1, sizeof(*list) + npages * sizeof(list->list[0]));
	if (!list) {
		return -ENOMEM;
	}
	list->count = npages;
	for (uint32_t i = 0; i < npages; ++i) {
		list->list[i].memfd = (uint32_t)memfd;
		list->list[i].offset = pages[i] * psize;
		list->list[i].size = psize;
	}

	dev = open("/dev/udmabuf", O_RDWR);
	if (dev < 0) {
		err = -errno;
		xnvme_cli_perr("open(/dev/udmabuf)", err);
		free(list);
		return err;
	}
	fd = ioctl(dev, UDMABUF_CREATE_LIST, list);
	err = fd < 0 ? -errno : 0;
	close(dev);
	free(list);
	if (err) {
		xnvme_cli_perr("UDMABUF_CREATE_LIST", err);
		return err;
	}

	*vaddr = mmap(NULL, npages * psize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (*vaddr == MAP_FAILED) {
		err = -errno;
		close(fd);
		return err;
	}

	return fd;
}

/** Read `nbytes` at `slba` into `buf` with one NVM Read */
static int
nvm_read_at(struct xnvme_dev *dev, uint64_t slba, void *buf, uint64_t nbytes)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct xnvme_cmd_prep_nvm_read_args args = {
		.nsid = xnvme_dev_get_nsid(dev),
		.slba = slba,
		.nlb = (uint16_t)(nbytes / geo->lba_nbytes - 1),
	};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, buf, nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: read at slba %" PRIu64 "; err(%d)", slba, err);
		xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
		return err ? err : -EIO;
	}

	return 0;
}

static int
nvm_rw(struct xnvme_dev *dev, int wr, char *buf, uint64_t nbytes)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	uint64_t step = geo->mdts_nbytes ? min_u64(geo->mdts_nbytes, 128 * 1024) : 4096;

	for (uint64_t off = 0; off < nbytes; off += step) {
		struct xnvme_cmd_ctx ctx = {0};
		uint64_t len = min_u64(step, nbytes - off);
		uint16_t nlb = (uint16_t)(len / geo->lba_nbytes - 1);
		uint64_t slba = off / geo->lba_nbytes;
		uint32_t nsid = xnvme_dev_get_nsid(dev);
		int err;

		xnvme_dev_get_cmd_ctx(dev, &ctx);
		if (wr) {
			struct xnvme_cmd_prep_nvm_write_args args = {
				.nsid = nsid, .slba = slba, .nlb = nlb};

			err = xnvme_cmd_prep_nvm_write(&ctx.cmd, &args);
		} else {
			struct xnvme_cmd_prep_nvm_read_args args = {
				.nsid = nsid, .slba = slba, .nlb = nlb};

			err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
		}
		if (!err) {
			err = xnvme_cmd_pass(&ctx, buf + off, len, NULL, 0);
		}
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			xnvme_cli_pinf("FAILED: %s at offset %" PRIu64 "; err(%d)",
				       wr ? "write" : "read", off, err);
			xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
			return err ? err : -EIO;
		}
	}

	return 0;
}

/** -EBUSY for a further udmabuf of `nbytes` registered at `at`, where it overlaps a registered
 * dma-buf; `what` names where, for the message */
static int
check_busy(struct xnvme_dev *dev, char *at, uint64_t nbytes, const char *what)
{
	void *mapped = MAP_FAILED;
	int memfd = -1, fd, err;

	fd = udmabuf_create(nbytes, &memfd, &mapped);
	err = fd < 0 ? fd : register_udmabuf(dev, fd, at);
	if ((fd >= 0) && !err) {
		xnvme_buf_unregister(dev, at);
		xnvme_cli_pinf("FAILED: registered a dma-buf %s", what);
		err = -EIO;
	} else if ((fd >= 0) && (err == -EBUSY)) {
		err = 0;
	} else if (fd >= 0) {
		xnvme_cli_pinf("FAILED: xnvme_buf_register_dmabuf() of a dma-buf %s; err(%d)",
			       what, err);
	}

	if (fd >= 0) {
		close(fd);
	}
	if (mapped != MAP_FAILED) {
		munmap(mapped, nbytes);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

static int
check_inside(struct xnvme_dev *dev, char *vaddr)
{
	int err;

	err = check_busy(dev, vaddr + 4096, 4096, "inside a registered one");
	err = err ? err : check_busy(dev, vaddr, NBYTES, "at the address of another");

	return err;
}

/** The dma-buf is registered at an address the caller chooses, here the second page of host
 * memory, so host memory from the first page on runs into it */
static int
check_below(struct xnvme_dev *dev)
{
	void *mapped = MAP_FAILED;
	int memfd = -1, fd, err;
	char *host;

	host = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (host == MAP_FAILED) {
		err = -errno;
		xnvme_cli_perr("mmap()", err);
		return err;
	}
	memset(host, 0, 8192);

	fd = udmabuf_create(4096, &memfd, &mapped);
	err = fd < 0 ? fd : register_udmabuf(dev, fd, host + 4096);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}

	err = xnvme_buf_register(dev, host, 8192);
	if (!err) {
		xnvme_buf_unregister(dev, host);
		xnvme_cli_pinf("FAILED: registered host memory running into a registered dma-buf");
		err = -EIO;
	} else if (err == -EBUSY) {
		err = 0;
	} else if (err == -ENOSYS) {
		xnvme_cli_pinf("SKIPPED: the device registers no host memory here");
		err = 0;
	} else {
		xnvme_cli_perr("xnvme_buf_register() running into a registered dma-buf", err);
	}

	if (xnvme_buf_unregister(dev, host + 4096) && !err) {
		xnvme_cli_pinf("FAILED: xnvme_buf_unregister()");
		err = -EIO;
	}

exit:
	if (fd >= 0) {
		close(fd);
	}
	if (mapped != MAP_FAILED) {
		munmap(mapped, 4096);
	}
	if (memfd >= 0) {
		close(memfd);
	}
	munmap(host, 8192);

	return err;
}

/** A memfd is not a dma-buf; registering it as one returns -EINVAL whatever vaddr names */
static int
check_memfd(struct xnvme_dev *dev, int memfd, char *vaddr)
{
	int err;

	err = register_udmabuf(dev, memfd, vaddr + NBYTES);
	if (!err) {
		xnvme_buf_unregister(dev, vaddr + NBYTES);
		xnvme_cli_pinf("FAILED: registered a memfd as a dma-buf");
		return -EIO;
	}
	if (err != -EINVAL) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf(memfd)", err);
		return err;
	}

	return 0;
}

/*
 * A vector over a heap buffer and the dma-buf reads into both: the process reaches its
 * controller as a client, which translates the heap and its dma-bufs through one table
 */
static int
check_mixed_iov(struct xnvme_dev *dev, const char *expected, char *vaddr)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t nbytes = geo->lba_nbytes > 4096 ? geo->lba_nbytes : 4096;
	struct xnvme_cmd_prep_nvm_read_args args = {
		.nsid = xnvme_dev_get_nsid(dev),
		.slba = 0,
		.nlb = (uint16_t)(2 * nbytes / geo->lba_nbytes - 1),
	};
	struct xnvme_cmd_ctx ctx = {0};
	struct iovec dvec[2];
	char *hbuf;
	int err;

	hbuf = xnvme_buf_alloc(dev, nbytes);
	if (!hbuf) {
		xnvme_cli_perr("xnvme_buf_alloc()", -errno);
		return -errno;
	}
	dvec[0] = (struct iovec){.iov_base = hbuf, .iov_len = nbytes};
	dvec[1] = (struct iovec){.iov_base = vaddr, .iov_len = nbytes};

	fill_complement(hbuf, expected, nbytes);
	fill_complement(vaddr, expected + nbytes, nbytes);
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_iov(&ctx, dvec, 2, 2 * nbytes, NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: a read into a vector over the heap and a dma-buf; err(%d)",
			       err);
		err = err ? err : -EIO;
	} else if (memcmp(hbuf, expected, nbytes) || memcmp(vaddr, expected + nbytes, nbytes)) {
		xnvme_cli_pinf("FAILED: the vector over the heap and a dma-buf differs");
		err = -EIO;
	}
	xnvme_buf_free(dev, hbuf);

	return err;
}

static int
check_iov(struct xnvme_dev *dev, const char *expected, char *vaddr)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t nbytes = geo->lba_nbytes > 4096 ? geo->lba_nbytes : 4096;
	struct iovec dvec[2] = {{.iov_base = vaddr + 2 * nbytes, .iov_len = nbytes},
				{.iov_base = vaddr, .iov_len = nbytes}};
	struct xnvme_cmd_prep_nvm_read_args args = {
		.nsid = xnvme_dev_get_nsid(dev),
		.slba = 0,
		.nlb = (uint16_t)(2 * nbytes / geo->lba_nbytes - 1),
	};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	fill_complement(vaddr + 2 * nbytes, expected, nbytes);
	fill_complement(vaddr, expected + nbytes, nbytes);
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_iov(&ctx, dvec, 2, 2 * nbytes, NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: a read into a vector over the dma-buf; err(%d)", err);
		return err ? err : -EIO;
	}
	if (memcmp(vaddr + 2 * nbytes, expected, nbytes) ||
	    memcmp(vaddr, expected + nbytes, nbytes)) {
		xnvme_cli_pinf("FAILED: the vector over the dma-buf differs from the namespace");
		return -EIO;
	}

	return 0;
}

static void
cb_status(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	*(int *)cb_arg = xnvme_cmd_ctx_cpl_status(ctx) ? -EIO : 1;
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

/** Read `nbytes` from LBA 0 through `queue` into `dvec`, with xnvme_cmd_pass() for one element and
 * xnvme_cmd_pass_iov() for more, and wait for the completion */
static int
queue_read(struct xnvme_dev *dev, struct xnvme_queue *queue, struct iovec *dvec, size_t dvec_cnt,
	   size_t nbytes)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(queue);
	struct xnvme_cmd_prep_nvm_read_args args = {
		.nsid = xnvme_dev_get_nsid(dev),
		.slba = 0,
		.nlb = (uint16_t)(nbytes / geo->lba_nbytes - 1),
	};
	int done = 0, err;

	xnvme_cmd_ctx_set_cb(ctx, cb_status, &done);
	err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &args);
	err = err               ? err
	      : (dvec_cnt == 1) ? xnvme_cmd_pass(ctx, dvec[0].iov_base, nbytes, NULL, 0)
				: xnvme_cmd_pass_iov(ctx, dvec, dvec_cnt, nbytes, NULL, 0);
	if (err) {
		xnvme_queue_put_cmd_ctx(queue, ctx);
		return err;
	}
	err = xnvme_queue_drain(queue);
	if (err < 0) {
		return err;
	}

	return (done == 1) ? 0 : -EIO;
}

static int
check_vtophys(struct xnvme_dev *dev, char *vaddr)
{
	uint64_t phys = 0, phys2 = 0;
	int err;

	err = xnvme_buf_vtophys(dev, vaddr, &phys);
	err = err ? err : xnvme_buf_vtophys(dev, vaddr + 4096, &phys2);
	if (err || !phys || !phys2 || (phys == phys2)) {
		xnvme_cli_pinf("FAILED: xnvme_buf_vtophys() of the dma-buf; err(%d)", err);
		return err ? err : -EIO;
	}

	return 0;
}

/** On a queue, a read into the dma-buf with xnvme_cmd_pass(), and with xnvme_cmd_pass_iov() into a
 * vector over it and into a vector over a heap buffer and the dma-buf */
static int
check_queue(struct xnvme_dev *dev, const char *expected, char *vaddr)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t nbytes = geo->lba_nbytes > 4096 ? geo->lba_nbytes : 4096;
	struct iovec whole[1] = {{.iov_base = vaddr, .iov_len = 2 * nbytes}};
	struct iovec dvec[2] = {{.iov_base = vaddr + 2 * nbytes, .iov_len = nbytes},
				{.iov_base = vaddr, .iov_len = nbytes}};
	struct iovec mixed[2];
	struct xnvme_queue *queue = NULL;
	char *hbuf = NULL;
	int err;

	err = xnvme_queue_init(dev, 16, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_init()", err);
		return err;
	}

	fill_complement(vaddr, expected, 2 * nbytes);
	err = queue_read(dev, queue, whole, 1, 2 * nbytes);
	if (err || memcmp(vaddr, expected, 2 * nbytes)) {
		xnvme_cli_pinf("FAILED: a read into the dma-buf on a queue; err(%d)", err);
		err = err ? err : -EIO;
		goto exit;
	}

	fill_complement(vaddr + 2 * nbytes, expected, nbytes);
	fill_complement(vaddr, expected + nbytes, nbytes);
	err = queue_read(dev, queue, dvec, 2, 2 * nbytes);
	if (err || memcmp(vaddr + 2 * nbytes, expected, nbytes) ||
	    memcmp(vaddr, expected + nbytes, nbytes)) {
		xnvme_cli_pinf("FAILED: a read into a vector over the dma-buf on a queue; err(%d)",
			       err);
		err = err ? err : -EIO;
		goto exit;
	}

	hbuf = xnvme_buf_alloc(dev, nbytes);
	if (!hbuf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	mixed[0] = (struct iovec){.iov_base = hbuf, .iov_len = nbytes};
	mixed[1] = (struct iovec){.iov_base = vaddr, .iov_len = nbytes};
	fill_complement(hbuf, expected, nbytes);
	fill_complement(vaddr, expected + nbytes, nbytes);
	err = queue_read(dev, queue, mixed, 2, 2 * nbytes);
	if (err || memcmp(hbuf, expected, nbytes) || memcmp(vaddr, expected + nbytes, nbytes)) {
		xnvme_cli_pinf(
			"FAILED: a read into a vector over the heap and a dma-buf on a queue; "
			"err(%d)",
			err);
		err = err ? err : -EIO;
		goto exit;
	}

exit:
	xnvme_buf_free(dev, hbuf);
	xnvme_queue_term(queue);

	return err;
}

/** Identify Controller into the dma-buf gives what it gives into memory from xnvme_buf_alloc() */
static int
check_admin(struct xnvme_dev *dev, char *vaddr)
{
	struct xnvme_cmd_prep_adm_identify_args args = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE};
	struct xnvme_cmd_ctx ctx = {0};
	char *idfy;
	int err;

	idfy = xnvme_buf_alloc(dev, 4096);
	if (!idfy) {
		return -ENOMEM;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, idfy, 4096, NULL, 0);
	if (!err) {
		fill_complement(vaddr, idfy, 4096);
		xnvme_dev_get_cmd_ctx(dev, &ctx);
		err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &args);
		err = err ? err : xnvme_cmd_pass_admin(&ctx, vaddr, 4096, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx) || memcmp(vaddr, idfy, 4096)) {
		xnvme_cli_pinf("FAILED: Identify Controller into the dma-buf; err(%d)", err);
		err = err ? err : -EIO;
	}
	xnvme_buf_free(dev, idfy);

	return err;
}

static int
test_rw(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	char *pattern = NULL, *hbuf = NULL;
	void *vaddr = MAP_FAILED;
	int memfd = -1, fd = -1, registered = 0, err;

	fd = udmabuf_create(NBYTES, &memfd, &vaddr);
	if (fd < 0) {
		err = fd;
		goto exit;
	}

	err = register_udmabuf(dev, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}
	registered = 1;

	pattern = malloc(NBYTES);
	hbuf = xnvme_buf_alloc(dev, NBYTES);
	if (!pattern || !hbuf) {
		err = -ENOMEM;
		goto exit;
	}

	for (uint64_t i = 0; i < NBYTES; ++i) {
		pattern[i] = (char)((i * 131) ^ (i >> 9));
	}
	memcpy(hbuf, pattern, NBYTES);
	memset(vaddr, 0, NBYTES);
	err = nvm_rw(dev, 1, hbuf, NBYTES);
	err = err ? err : nvm_rw(dev, 0, vaddr, NBYTES);
	if (err) {
		goto exit;
	}
	if (memcmp(vaddr, pattern, NBYTES)) {
		xnvme_cli_pinf("FAILED: the dma-buf differs from the namespace read into it");
		err = -EIO;
		goto exit;
	}
	xnvme_cli_pinf("LGTM: read from the namespace into the dma-buf");

	for (uint64_t i = 0; i < NBYTES; ++i) {
		pattern[i] = (char)~((i * 7) ^ (i >> 11));
	}
	memcpy(vaddr, pattern, NBYTES);
	memset(hbuf, 0, NBYTES);
	err = nvm_rw(dev, 1, vaddr, NBYTES);
	err = err ? err : nvm_rw(dev, 0, hbuf, NBYTES);
	if (err) {
		goto exit;
	}
	if (memcmp(hbuf, pattern, NBYTES)) {
		xnvme_cli_pinf("FAILED: the namespace differs from the dma-buf written to it");
		err = -EIO;
		goto exit;
	}
	xnvme_cli_pinf("LGTM: wrote from the dma-buf onto the namespace");

	err = check_iov(dev, hbuf, vaddr);
	err = err ? err : check_vtophys(dev, vaddr);
	err = err ? err : check_queue(dev, hbuf, vaddr);
	err = err ? err : check_admin(dev, vaddr);
	if (err) {
		goto exit;
	}
	xnvme_cli_pinf("LGTM: read into the dma-buf on a queue and into a vector over it, "
		       "identified into it, and translated it");

	err = check_inside(dev, vaddr);
	err = err ? err : check_mixed_iov(dev, hbuf, vaddr);
	if (err) {
		goto exit;
	}
	xnvme_cli_pinf(
		"LGTM: -EBUSY for a dma-buf inside it or at its address, read into a vector "
		"over it and the heap");

	if (cli->args.alt_uri) {
		struct xnvme_opts opts = {0};
		struct xnvme_dev *dev2;
		char *hbuf2;

		xnvme_opts_set_defaults(&opts);
		err = xnvme_cli_to_opts(cli, &opts);
		err = err ? err : xnvme_dev_open_uri(cli->args.alt_uri, &opts, &dev2);
		if (err) {
			xnvme_cli_perr("xnvme_dev_open_uri(--alt-uri)", err);
			goto exit;
		}
		// The namespace behind --alt-uri is only read, so it is compared with itself
		hbuf2 = xnvme_buf_alloc(dev2, NBYTES);
		err = hbuf2 ? nvm_rw(dev2, 0, hbuf2, NBYTES) : -ENOMEM;
		err = err ? err : register_udmabuf(dev2, fd, vaddr);
		if (!err) {
			fill_complement(vaddr, hbuf2, NBYTES);
			err = nvm_rw(dev2, 0, vaddr, NBYTES);
			err = err ? err : (memcmp(vaddr, hbuf2, NBYTES) ? -EIO : 0);
			err = err ? err : xnvme_buf_unregister(dev2, vaddr);
		}
		xnvme_buf_free(dev2, hbuf2);
		xnvme_dev_close(dev2);
		if (err) {
			xnvme_cli_perr("the dma-buf through --alt-uri", err);
			goto exit;
		}
		xnvme_cli_pinf("LGTM: read into the dma-buf through %s", cli->args.alt_uri);
	}

	err = xnvme_buf_unregister(dev, vaddr);
	registered = 0;
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister()", err);
		goto exit;
	}
	xnvme_cli_pinf("LGTM: unregistered");

exit:
	if (registered) {
		xnvme_buf_unregister(dev, vaddr);
	}
	if (fd >= 0) {
		close(fd);
	}
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, NBYTES);
	}
	if (memfd >= 0) {
		close(memfd);
	}
	xnvme_buf_free(dev, hbuf);
	free(pattern);

	return err;
}

static int
check_inside_alt(struct xnvme_cli *cli, int fd, char *vaddr)
{
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev2;
	int err;

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	err = err ? err : xnvme_dev_open_uri(cli->args.alt_uri, &opts, &dev2);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri(--alt-uri)", err);
		return err;
	}

	err = register_udmabuf(dev2, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf(--alt-uri)", err);
	} else {
		err = check_inside(dev2, vaddr);
		if (xnvme_buf_unregister(dev2, vaddr) && !err) {
			xnvme_cli_pinf("FAILED: xnvme_buf_unregister(--alt-uri)");
			err = -EIO;
		}
	}
	xnvme_dev_close(dev2);

	return err;
}

/** Registering the dma-buf again at its address takes a reference, so after one of two
 * unregisters the dma-buf is still registered and a udmabuf inside it gets -EBUSY */
static int
check_again(struct xnvme_dev *dev, int fd, char *vaddr)
{
	int err;

	err = register_udmabuf(dev, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf(), again", err);
		return err;
	}
	err = xnvme_buf_unregister(dev, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister(), the first of two", err);
		return err;
	}

	return check_busy(dev, vaddr + 4096, 4096, "inside one after one of two unregisters");
}

static int
test_inside(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	void *vaddr = MAP_FAILED;
	int memfd = -1, fd, err;

	fd = udmabuf_create(NBYTES, &memfd, &vaddr);
	if (fd < 0) {
		err = fd;
		goto exit;
	}
	err = register_udmabuf(dev, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}
	err = check_inside(dev, vaddr);
	err = err ? err : check_below(dev);
	err = err ? err : check_memfd(dev, memfd, vaddr);
	if (!err && cli->args.alt_uri) {
		err = check_inside_alt(cli, fd, vaddr);
	}
	err = err ? err : check_again(dev, fd, vaddr);
	if (xnvme_buf_unregister(dev, vaddr) && !err) {
		xnvme_cli_pinf("FAILED: xnvme_buf_unregister()");
		err = -EIO;
	}
	if (!err) {
		xnvme_cli_pinf("LGTM: -EBUSY for what overlaps a registered dma-buf, -EINVAL for "
			       "a memfd, a reference for each registration");
	}

exit:
	if (fd >= 0) {
		close(fd);
	}
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, NBYTES);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

static void
cb_put(struct xnvme_cmd_ctx *ctx, void *XNVME_UNUSED(cb_arg))
{
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

/** On io_uring_dmabuf, a read whose payload the kernel takes as an address returns -EINVAL on a
 * queue, and xnvme_cmd_pass() on a queue reads into the dma-buf registered at `vaddr`, whose CPU
 * mapping is `mapped` */
static int
check_untranslated_async(struct xnvme_dev *dev, char *vaddr, char *host, char *mapped)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct iovec dvec[1] = {{.iov_base = vaddr, .iov_len = geo->lba_nbytes}};
	struct xnvme_cmd_prep_nvm_read_args one = {.nsid = xnvme_dev_get_nsid(dev)};
	struct xnvme_cmd_prep_nvm_read_args two = {
		.nsid = xnvme_dev_get_nsid(dev),
		.nlb = (uint16_t)(8192 / geo->lba_nbytes - 1),
	};
	struct xnvme_queue *queue = NULL;
	struct xnvme_cmd_ctx *ctx;
	int err;

	err = xnvme_queue_init(dev, 16, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_init()", err);
		return err;
	}
	xnvme_queue_set_cb(queue, cb_put, NULL);

	ctx = xnvme_queue_get_cmd_ctx(queue);
	err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &one);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_nvm_read()", err);
		goto exit;
	}
	err = xnvme_cmd_pass_iov(ctx, dvec, 1, geo->lba_nbytes, NULL, 0);
	if (err != -EINVAL) {
		xnvme_cli_pinf("FAILED: a vector over the dma-buf on a queue; err(%d)", err);
		err = err ? err : -EIO;
		goto exit;
	}
	xnvme_queue_put_cmd_ctx(queue, ctx);

	ctx = xnvme_queue_get_cmd_ctx(queue);
	err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &two);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_nvm_read()", err);
		goto exit;
	}
	err = xnvme_cmd_pass(ctx, host, 8192, NULL, 0);
	if (err != -EINVAL) {
		xnvme_cli_pinf("FAILED: host memory running into a dma-buf on a queue; err(%d)",
			       err);
		err = err ? err : -EIO;
		goto exit;
	}
	xnvme_queue_put_cmd_ctx(queue, ctx);

	// The first page of host memory is outside the dma-buf, so the kernel reads into it
	dvec[0] = (struct iovec){.iov_base = host, .iov_len = 4096};
	err = queue_read(dev, queue, dvec, 1, 4096);
	if (err) {
		xnvme_cli_pinf("FAILED: a read into host memory on a queue; err(%d)", err);
		goto exit;
	}
	fill_complement(mapped, host, 4096);
	dvec[0] = (struct iovec){.iov_base = vaddr, .iov_len = 4096};
	err = queue_read(dev, queue, dvec, 1, 4096);
	if (err) {
		xnvme_cli_pinf("FAILED: a read into the dma-buf on a queue; err(%d)", err);
		goto exit;
	}
	if (memcmp(mapped, host, 4096)) {
		xnvme_cli_pinf("FAILED: the dma-buf differs from the namespace read into it");
		err = -EIO;
		goto exit;
	}

exit:
	xnvme_queue_drain(queue);
	xnvme_queue_term(queue);

	return err;
}

static int
check_untranslated_sync(struct xnvme_dev *dev, char *vaddr)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct iovec dvec[1] = {{.iov_base = vaddr, .iov_len = geo->lba_nbytes}};
	struct xnvme_cmd_prep_nvm_read_args read = {.nsid = xnvme_dev_get_nsid(dev)};
	struct xnvme_cmd_prep_adm_identify_args idfy = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &read);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_nvm_read()", err);
		return err;
	}
	err = xnvme_cmd_pass(&ctx, vaddr, geo->lba_nbytes, NULL, 0);
	if (err != -EINVAL) {
		xnvme_cli_pinf("FAILED: a synchronous read into the dma-buf; err(%d)", err);
		return err ? err : -EIO;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &read);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_nvm_read()", err);
		return err;
	}
	err = xnvme_cmd_pass_iov(&ctx, dvec, 1, geo->lba_nbytes, NULL, 0);
	if (err != -EINVAL) {
		xnvme_cli_pinf(
			"FAILED: a synchronous read into a vector over the dma-buf; err(%d)", err);
		return err ? err : -EIO;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &idfy);
	if (err) {
		xnvme_cli_perr("xnvme_cmd_prep_adm_identify()", err);
		return err;
	}
	err = xnvme_cmd_pass_admin(&ctx, vaddr, 4096, NULL, 0);
	if (err != -EINVAL) {
		xnvme_cli_pinf("FAILED: an admin command into the dma-buf; err(%d)", err);
		return err ? err : -EIO;
	}

	return 0;
}

/** Host memory of two pages with a dma-buf registered at its second page, as in check_below() */
static int
test_untranslated(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	void *mapped = MAP_FAILED;
	int memfd = -1, fd = -1, registered = 0, err;
	char *host;

	host = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (host == MAP_FAILED) {
		err = -errno;
		xnvme_cli_perr("mmap()", err);
		return err;
	}
	memset(host, 0, 8192);

	fd = udmabuf_create(4096, &memfd, &mapped);
	err = fd < 0 ? fd : register_udmabuf(dev, fd, host + 4096);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}
	registered = 1;

	err = check_untranslated_sync(dev, host + 4096);
	err = err ? err : check_untranslated_async(dev, host + 4096, host, mapped);
	if (!err) {
		xnvme_cli_pinf("LGTM: -EINVAL for each payload the kernel would take "
			       "untranslated, and a read into the dma-buf on a queue");
	}

exit:
	if (registered && xnvme_buf_unregister(dev, host + 4096) && !err) {
		xnvme_cli_pinf("FAILED: xnvme_buf_unregister()");
		err = -EIO;
	}
	if (fd >= 0) {
		close(fd);
	}
	if (mapped != MAP_FAILED) {
		munmap(mapped, 4096);
	}
	if (memfd >= 0) {
		close(memfd);
	}
	munmap(host, 8192);

	return err;
}

/** Host memory and a dma-buf are registered under one address space; the udmabuf's own mapping is
 * the host memory, so either registration of that range must fail while the other holds it */
static int
test_overlap(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	void *vaddr = MAP_FAILED;
	unsigned int mfd_flags = 0;
	int memfd = -1, fd, err;
	size_t align, nbytes;

	err = xnvme_buf_get_alignment(dev, &align);
	if (err == -ENOSYS) {
		xnvme_cli_pinf("SKIPPED: the device registers no host memory here");
		return 0;
	}
	if (err) {
		xnvme_cli_perr("xnvme_buf_get_alignment()", err);
		return err;
	}

	// Without an IOMMU, upcie registers host memory only in hugetlb pages of the heap, whose
	// size is the alignment
	nbytes = (NBYTES > align) ? NBYTES : align;
	if (align > (size_t)sysconf(_SC_PAGESIZE)) {
		mfd_flags = MFD_HUGETLB;
	}
	fd = udmabuf_create_flags(nbytes, mfd_flags, &memfd, &vaddr);
	if (fd < 0) {
		err = fd;
		goto exit;
	}

	err = register_udmabuf(dev, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}
	err = xnvme_buf_register(dev, vaddr, nbytes);
	if (err != -EBUSY) {
		xnvme_cli_pinf(
			"FAILED: host memory over a registered dma-buf; err(%d), want -EBUSY",
			err);
		if (!err) {
			xnvme_buf_unregister(dev, vaddr);
		}
		xnvme_buf_unregister(dev, vaddr);
		err = -EIO;
		goto exit;
	}
	err = xnvme_buf_unregister(dev, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister(dma-buf)", err);
		goto exit;
	}

	err = xnvme_buf_register(dev, vaddr, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	err = register_udmabuf(dev, fd, vaddr);
	if (err != -EBUSY) {
		xnvme_cli_pinf(
			"FAILED: a dma-buf over registered host memory; err(%d), want -EBUSY",
			err);
		if (!err) {
			xnvme_buf_unregister(dev, vaddr);
		}
		xnvme_buf_unregister(dev, vaddr);
		err = -EIO;
		goto exit;
	}
	err = xnvme_buf_unregister(dev, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister(host memory)", err);
		goto exit;
	}
	xnvme_cli_pinf(
		"LGTM: -EBUSY for host memory over a dma-buf, and for a dma-buf over host memory");

exit:
	if (fd >= 0) {
		close(fd);
	}
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, nbytes);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

/**
 * Two dma-bufs over pages of one memfd, [0, 1] and [0, 2], share their first page and differ in
 * the second; a read into each lands in that dma-buf's own pages. Reads only.
 */
static int
test_shared_page(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t psize = (size_t)sysconf(_SC_PAGESIZE);
	const uint32_t pages[2][2] = {{0, 1}, {0, 2}};
	const uint64_t slba[2] = {0, (1UL << 20) / geo->lba_nbytes};
	size_t nbytes = 2 * psize;
	char *expected[2] = {NULL, NULL};
	void *vaddr[2] = {MAP_FAILED, MAP_FAILED};
	int fd[2] = {-1, -1}, registered[2] = {0, 0};
	char *host = MAP_FAILED;
	int memfd = -1, err = 0;

	if ((psize % geo->lba_nbytes) || (geo->mdts_nbytes && (geo->mdts_nbytes < nbytes))) {
		xnvme_cli_pinf("SKIPPED: two pages are not one read of whole blocks here");
		return 0;
	}

	memfd = memfd_create("xnvme-test-udmabuf", MFD_ALLOW_SEALING);
	if ((memfd < 0) || ftruncate(memfd, 3 * psize) ||
	    fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		err = -errno;
		xnvme_cli_perr("memfd", err);
		goto exit;
	}
	host = mmap(NULL, 3 * psize, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	if (host == MAP_FAILED) {
		err = -errno;
		goto exit;
	}

	for (int i = 0; i < 2; ++i) {
		expected[i] = xnvme_buf_alloc(dev, nbytes);
		if (!expected[i]) {
			err = -errno;
			xnvme_cli_perr("xnvme_buf_alloc()", err);
			goto exit;
		}
		err = nvm_read_at(dev, slba[i], expected[i], nbytes);
		if (err) {
			goto exit;
		}
	}
	for (int i = 0; i < 2; ++i) {
		fd[i] = udmabuf_create_pages(memfd, pages[i], 2, &vaddr[i]);
		if (fd[i] < 0) {
			err = fd[i];
			goto exit;
		}
		err = register_udmabuf(dev, fd[i], vaddr[i]);
		if (err) {
			xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
			goto exit;
		}
		registered[i] = 1;
	}

	for (int i = 0; i < 2; ++i) {
		for (int p = 0; p < 2; ++p) {
			fill_complement(host + pages[i][p] * psize, expected[i] + p * psize,
					psize);
		}
		err = nvm_read_at(dev, slba[i], vaddr[i], nbytes);
		if (err) {
			goto exit;
		}
		for (int p = 0; p < 2; ++p) {
			if (memcmp(host + pages[i][p] * psize, expected[i] + p * psize, psize)) {
				xnvme_cli_pinf("FAILED: the read into dma-buf %d did not land in "
					       "memfd page %u",
					       i, pages[i][p]);
				err = -EIO;
				goto exit;
			}
		}
	}
	// The second read wrote page 0 again, and must have left page 1 as the first read left it
	if (memcmp(host + psize, expected[0] + psize, psize)) {
		xnvme_cli_pinf("FAILED: the read into dma-buf 1 wrote memfd page 1, of dma-buf 0");
		err = -EIO;
		goto exit;
	}
	xnvme_cli_pinf("LGTM: two dma-bufs sharing their first page each took their own read");

exit:
	for (int i = 0; i < 2; ++i) {
		if (registered[i]) {
			xnvme_buf_unregister(dev, vaddr[i]);
		}
		if (vaddr[i] != MAP_FAILED) {
			munmap(vaddr[i], nbytes);
		}
		if (fd[i] >= 0) {
			close(fd[i]);
		}
		if (expected[i]) {
			xnvme_buf_free(dev, expected[i]);
		}
	}
	if (host != MAP_FAILED) {
		munmap(host, 3 * psize);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

/** The descriptors of this process, other than `except`, that refer to the file `st` */
static int
fds_of(const struct stat *st, int except)
{
	struct dirent *entry;
	int count = 0;
	DIR *dir;

	dir = opendir("/proc/self/fd");
	if (!dir) {
		return -errno;
	}
	while ((entry = readdir(dir))) {
		struct stat other;
		int fd;

		if ((sscanf(entry->d_name, "%d", &fd) != 1) || (fd == except) ||
		    (fd == dirfd(dir)) || fstat(fd, &other)) {
			continue;
		}
		count += (other.st_dev == st->st_dev) && (other.st_ino == st->st_ino);
	}
	closedir(dir);

	return count;
}

/**
 * A dma-buf still registered when the controller closes is let go: no descriptor of this process
 * refers to it after the close, other than the caller's own
 */
static int
test_close_registered(struct xnvme_cli *cli)
{
	void *vaddr = MAP_FAILED;
	struct stat st;
	int memfd = -1, fd, held, err;

	fd = udmabuf_create(NBYTES, &memfd, &vaddr);
	if (fd < 0) {
		err = fd;
		goto exit;
	}
	if (fstat(fd, &st)) {
		err = -errno;
		goto exit;
	}
	err = register_udmabuf(cli->args.dev, fd, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}
	held = fds_of(&st, fd);
	if (held <= 0) {
		xnvme_cli_pinf("SKIPPED: the registration holds no descriptor of the dma-buf");
		goto exit;
	}

	xnvme_dev_close(cli->args.dev);
	cli->args.dev = NULL;

	held = fds_of(&st, fd);
	if (held) {
		xnvme_cli_pinf("FAILED: %d descriptors of the dma-buf after the close", held);
		err = held < 0 ? held : -EIO;
		goto exit;
	}
	xnvme_cli_pinf("LGTM: the close let go of the dma-buf registered through it");

exit:
	if (fd >= 0) {
		close(fd);
	}
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, NBYTES);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

/** The range is PROT_NONE, as a caller's is whose memory the CPU cannot access, so an access by
 * the library faults; the bytes are checked through the memfd's own mapping */
static int
test_reserved(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	char *pattern = NULL, *hbuf = NULL;
	void *mapped = MAP_FAILED, *reserved = MAP_FAILED;
	int memfd = -1, fd = -1, registered = 0, err;

	fd = udmabuf_create(NBYTES, &memfd, &mapped);
	if (fd < 0) {
		err = fd;
		goto exit;
	}
	reserved =
		mmap(NULL, NBYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (reserved == MAP_FAILED) {
		err = -errno;
		goto exit;
	}

	err = register_udmabuf(dev, fd, reserved);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf(PROT_NONE)", err);
		goto exit;
	}
	registered = 1;

	pattern = malloc(NBYTES);
	hbuf = xnvme_buf_alloc(dev, NBYTES);
	if (!pattern || !hbuf) {
		err = -ENOMEM;
		goto exit;
	}

	for (uint64_t i = 0; i < NBYTES; ++i) {
		pattern[i] = (char)((i * 13) ^ (i >> 9));
	}
	memcpy(mapped, pattern, NBYTES);
	memset(hbuf, 0, NBYTES);
	err = nvm_rw(dev, 1, reserved, NBYTES);
	err = err ? err : nvm_rw(dev, 0, hbuf, NBYTES);
	if (err) {
		goto exit;
	}
	if (memcmp(hbuf, pattern, NBYTES)) {
		xnvme_cli_pinf("FAILED: the namespace differs from the dma-buf written to it");
		err = -EIO;
		goto exit;
	}
	memset(mapped, 0, NBYTES);
	err = nvm_rw(dev, 0, reserved, NBYTES);
	if (err) {
		goto exit;
	}
	if (memcmp(mapped, pattern, NBYTES)) {
		xnvme_cli_pinf("FAILED: the dma-buf differs from the namespace read into it");
		err = -EIO;
		goto exit;
	}

	err = xnvme_buf_unregister(dev, reserved);
	registered = 0;
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister()", err);
		goto exit;
	}
	xnvme_cli_pinf("LGTM: written from and read into a dma-buf registered under PROT_NONE");

exit:
	if (registered) {
		xnvme_buf_unregister(dev, reserved);
	}
	if (reserved != MAP_FAILED) {
		munmap(reserved, NBYTES);
	}
	if (fd >= 0) {
		close(fd);
	}
	if (mapped != MAP_FAILED) {
		munmap(mapped, NBYTES);
	}
	if (memfd >= 0) {
		close(memfd);
	}
	xnvme_buf_free(dev, hbuf);
	free(pattern);

	return err;
}

#define MANY 100

/** More dma-bufs than a registration table starts out with, each read into and compared */
static int
test_many(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	uint64_t nbytes = geo->lba_nbytes > 4096 ? geo->lba_nbytes : 4096;
	int memfd[MANY], fd[MANY], registered[MANY] = {0};
	void *vaddr[MANY];
	char *hbuf = NULL;
	int err = 0;

	for (int i = 0; i < MANY; ++i) {
		memfd[i] = -1;
		fd[i] = -1;
		vaddr[i] = MAP_FAILED;
	}

	hbuf = xnvme_buf_alloc(dev, nbytes);
	if (!hbuf) {
		err = -ENOMEM;
		goto exit;
	}
	err = nvm_rw(dev, 0, hbuf, nbytes);
	if (err) {
		goto exit;
	}

	for (int i = 0; i < MANY; ++i) {
		fd[i] = udmabuf_create(nbytes, &memfd[i], &vaddr[i]);
		if (fd[i] < 0) {
			err = fd[i];
			goto exit;
		}
		err = register_udmabuf(dev, fd[i], vaddr[i]);
		if (err) {
			xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
			goto exit;
		}
		registered[i] = 1;
	}
	for (int i = 0; i < MANY; ++i) {
		fill_complement(vaddr[i], hbuf, nbytes);
		err = nvm_rw(dev, 0, vaddr[i], nbytes);
		if (err) {
			goto exit;
		}
		if (memcmp(vaddr[i], hbuf, nbytes)) {
			xnvme_cli_pinf(
				"FAILED: dma-buf %d differs from the namespace read into it", i);
			err = -EIO;
			goto exit;
		}
	}
	for (int i = 0; i < MANY; ++i) {
		err = xnvme_buf_unregister(dev, vaddr[i]);
		registered[i] = 0;
		if (err) {
			xnvme_cli_perr("xnvme_buf_unregister()", err);
			goto exit;
		}
	}
	xnvme_cli_pinf("LGTM: %d dma-bufs registered, read into and unregistered", MANY);

exit:
	for (int i = 0; i < MANY; ++i) {
		if (registered[i]) {
			xnvme_buf_unregister(dev, vaddr[i]);
		}
		if (fd[i] >= 0) {
			close(fd[i]);
		}
		if (vaddr[i] != MAP_FAILED) {
			munmap(vaddr[i], nbytes);
		}
		if (memfd[i] >= 0) {
			close(memfd[i]);
		}
	}
	xnvme_buf_free(dev, hbuf);

	return err;
}

/** Write the first LBA of the namespace with its metadata from `mbuf` */
static int
mptr_write(struct xnvme_dev *dev, void *mbuf)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct xnvme_cmd_prep_nvm_write_args args = {.nsid = xnvme_dev_get_nsid(dev)};
	struct xnvme_cmd_ctx ctx = {0};
	void *dbuf;
	int err;

	dbuf = xnvme_buf_alloc(dev, geo->lba_nbytes);
	if (!dbuf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(dbuf, 0, geo->lba_nbytes);

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_nvm_write(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, dbuf, geo->lba_nbytes, mbuf, geo->nbytes_oob);
	}
	if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = -EIO;
	}
	xnvme_buf_free(dev, dbuf);

	return err;
}

/**
 * A metadata buffer that ends past the registered dma-buf is refused
 *
 * MPTR addresses one contiguous buffer, so without the check the controller reads the bytes past
 * the dma-buf from whatever follows its last page in the address space of the controller. The
 * dma-buf is one page; a metadata buffer at its start is the control.
 */
static int
test_mptr(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	void *mapped = MAP_FAILED;
	int fd, memfd = -1, err;

	if (geo->nbytes_oob < 2) {
		xnvme_cli_pinf("SKIPPED: the namespace has %u bytes of separate metadata",
			       geo->nbytes_oob);
		return -ENOTSUP;
	}

	fd = udmabuf_create(4096, &memfd, &mapped);
	if (fd < 0) {
		err = fd;
		goto exit;
	}
	err = register_udmabuf(dev, fd, mapped);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
		goto exit;
	}

	err = mptr_write(dev, mapped);
	if (err) {
		xnvme_cli_pinf(
			"FAILED: a write with its metadata at the start of the dma-buf; err(%d)",
			err);
	} else {
		err = mptr_write(dev, (char *)mapped + 4096 - geo->nbytes_oob / 2);
		if (err == -EINVAL) {
			xnvme_cli_pinf("LGTM: -EINVAL for metadata that ends past the dma-buf");
			err = 0;
		} else {
			xnvme_cli_pinf(
				"FAILED: a write with its metadata past the dma-buf; err(%d)",
				err);
			err = err ? err : -EIO;
		}
	}

	if (xnvme_buf_unregister(dev, mapped) && !err) {
		xnvme_cli_pinf("FAILED: xnvme_buf_unregister()");
		err = -EIO;
	}

exit:
	if (fd >= 0) {
		close(fd);
	}
	if (mapped != MAP_FAILED) {
		munmap(mapped, 4096);
	}
	if (memfd >= 0) {
		close(memfd);
	}

	return err;
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"rw",
		"Read into and write from a dma-buf that udmabuf exports of a memfd",
		"Read into and write from a dma-buf that udmabuf exports of a memfd",
		test_rw,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_ALT_URI, XNVME_CLI_LOPT},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"inside",
		"Expect -EBUSY for what overlaps a registered dma-buf, and -EINVAL for a memfd",
		"Expect -EBUSY for what overlaps a registered dma-buf, and -EINVAL for a memfd",
		test_inside,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_ALT_URI, XNVME_CLI_LOPT},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"untranslated",
		"Expect -EINVAL for a payload in a registered dma-buf the kernel would take "
		"untranslated",
		"Expect -EINVAL for a payload in a registered dma-buf the kernel would take "
		"untranslated",
		test_untranslated,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"overlap",
		"Expect -EBUSY for host memory and a dma-buf registered over each other",
		"Expect -EBUSY for host memory and a dma-buf registered over each other",
		test_overlap,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"reserved",
		"Write and read through a dma-buf registered under a PROT_NONE range",
		"Write and read through a dma-buf registered under a PROT_NONE range",
		test_reserved,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"mptr",
		"Expect -EINVAL for a metadata buffer that ends past a registered dma-buf",
		"Expect -EINVAL for a metadata buffer that ends past a registered dma-buf",
		test_mptr,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"shared-page",
		"Read into two dma-bufs of one memfd that share their first page",
		"Read into two dma-bufs of one memfd that share their first page",
		test_shared_page,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_DMABUF_MAP, XNVME_CLI_LOPT},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"close-registered",
		"Close the controller while a dma-buf is registered through it",
		"Close the controller while a dma-buf is registered through it",
		test_close_registered,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_DMABUF_MAP, XNVME_CLI_LOPT},
			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"many",
		"Register more dma-bufs than a registration table starts out with",
		"Register more dma-bufs than a registration table starts out with",
		test_many,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			XNVME_CLI_SYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test I/O through a dma-buf udmabuf exports",
	.descr_short = "Test I/O through a dma-buf udmabuf exports",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
