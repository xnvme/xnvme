// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <libxnvme.h>
#ifdef XNVME_HIP_ENABLED
#include <glob.h>
#include <inttypes.h>
#include <stdio.h>
#include <hip/hip_runtime_api.h>
#endif

static int
test_mem_map_unmap(struct xnvme_cli *cli)
{
	uint64_t count = cli->args.count;
	size_t align;
	int nerr = 0, err;

	xnvme_cli_pinf("count: %zu", count);

	err = xnvme_buf_get_alignment(cli->args.dev, &align);
	if (err) {
		xnvme_cli_perr("xnvme_buf_get_alignment()", err);
		return err;
	}
	xnvme_cli_pinf("alignment: %zu", align);

	for (uint64_t i = 0; i < count; ++i) {
		size_t buf_nbytes = 1ULL << i;
		void *buf;

		// The memory to register starts and ends on the alignment
		buf_nbytes = (buf_nbytes + align - 1) & ~(align - 1);

		printf("\n");
		xnvme_cli_pinf("[register/unregister] i: %zu, buf_nbytes: %zu", i + 1, buf_nbytes);

		buf = xnvme_buf_virt_alloc(align, buf_nbytes);
		if (!buf) {
			xnvme_cli_perr("xnvme_buf_virt_alloc()", -errno);
			nerr += 1;
			continue;
		}

		err = xnvme_buf_register(cli->args.dev, buf, buf_nbytes);
		if (err) {
			xnvme_cli_perr("xnvme_buf_register()", err);
			nerr += 1;
			xnvme_buf_virt_free(buf);
			continue;
		}

		err = xnvme_buf_unregister(cli->args.dev, buf);
		if (err) {
			xnvme_cli_perr("xnvme_buf_unregister()", err);
			nerr += 1;
		}

		xnvme_buf_virt_free(buf);
	}

	if (nerr) {
		xnvme_cli_pinf("--={[ Got Errors - see details above ]}=--");
		xnvme_cli_pinf("nerr: %d out of count: %zu", nerr, count);
	} else {
		xnvme_cli_pinf("LGTM: xnvme_buf_{register,unregister}");
	}
	printf("\n");

	return nerr ? -ENOMEM : 0;
}

/**
 * Read the first LBA into the given buffer, to tell that it is still usable as payload
 */
static int
read_into(struct xnvme_dev *dev, void *buf)
{
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);

	struct xnvme_cmd_prep_nvm_read_args rd = {
		.nsid = xnvme_dev_get_nsid(dev),
	};

	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, buf, (size_t)xnvme_dev_get_geo(ctx.dev)->lba_nbytes,
				     NULL, 0);
	}
	if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = -EIO;
	}

	return err;
}

static int
register_unregister(struct xnvme_dev *dev, void *buf, size_t nbytes, const char *what)
{
	int err;

	err = xnvme_buf_register(dev, buf, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		xnvme_cli_pinf("FAILED: registering %s", what);
		return err;
	}

	err = xnvme_buf_unregister(dev, buf);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister()", err);
		xnvme_cli_pinf("FAILED: unregistering %s", what);
	}

	return err;
}

/**
 * Registrations are counted: registering memory from xnvme_buf_alloc() leaves it be, and a range
 * within a registered one is counted on it, so unregistering either leaves the memory usable
 */
static int
test_register_counted(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t align, nbytes;
	uint8_t *buf;
	int err;

	err = xnvme_buf_get_alignment(dev, &align);
	if (err) {
		xnvme_cli_perr("xnvme_buf_get_alignment()", err);
		return err;
	}
	nbytes = (geo->lba_nbytes + align - 1) & ~(align - 1);
	xnvme_cli_pinf("alignment: %zu, nbytes: %zu", align, nbytes);

	buf = xnvme_buf_alloc(dev, nbytes);
	if (!buf) {
		xnvme_cli_perr("xnvme_buf_alloc()", -errno);
		return -errno;
	}
	err = register_unregister(dev, buf, nbytes, "memory from xnvme_buf_alloc()");
	if (!err) {
		err = read_into(dev, buf);
		if (err) {
			xnvme_cli_pinf(
				"FAILED: reading into memory from xnvme_buf_alloc(), err: %d",
				err);
		}
	}
	xnvme_buf_free(dev, buf);
	if (err) {
		return err;
	}

	buf = xnvme_buf_virt_alloc(align, 2 * nbytes);
	if (!buf) {
		xnvme_cli_perr("xnvme_buf_virt_alloc()", -errno);
		return -errno;
	}
	err = xnvme_buf_register(dev, buf, 2 * nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	err = register_unregister(dev, buf + nbytes, nbytes, "a range within a registered one");
	if (!err) {
		err = read_into(dev, buf);
		if (err) {
			xnvme_cli_pinf("FAILED: reading into the registered range, err: %d", err);
		}
	}
	if (xnvme_buf_unregister(dev, buf)) {
		xnvme_cli_pinf("FAILED: unregistering the registered range");
		err = err ? err : -EIO;
	}

exit:
	xnvme_buf_virt_free(buf);

	if (!err) {
		xnvme_cli_pinf("LGTM: registrations are counted");
	}

	return err;
}

static int
read_lbas(struct xnvme_dev *dev, uint16_t nlb, void *buf)
{
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);

	struct xnvme_cmd_prep_nvm_read_args rd = {
		.nsid = xnvme_dev_get_nsid(dev),
		.nlb = nlb,
	};

	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, buf,
				     (size_t)(nlb + 1) * xnvme_dev_get_geo(ctx.dev)->lba_nbytes,
				     NULL, 0);
	}
	if (!err && xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = -EIO;
	}

	return err;
}

struct read_done {
	int done;
	int err;
};

static void
on_read(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	struct read_done *done = cb_arg;

	done->done = 1;
	done->err = xnvme_cmd_ctx_cpl_status(ctx) ? -EIO : 0;
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

/**
 * As read_lbas(), through a queue
 *
 * On io_uring_dmabuf it is a command on a queue that looks registered device memory up; the
 * sync interface there is the kernel's ioctl.
 */
static int
read_lbas_queued(struct xnvme_dev *dev, uint16_t nlb, void *buf)
{
	struct xnvme_cmd_prep_nvm_read_args rd = {
		.nsid = xnvme_dev_get_nsid(dev),
		.nlb = nlb,
	};
	struct read_done done = {0};
	struct xnvme_queue *queue = NULL;
	struct xnvme_cmd_ctx *ctx;
	int err;

	err = xnvme_queue_init(dev, 2, 0, &queue);
	if (err) {
		return err;
	}

	ctx = xnvme_queue_get_cmd_ctx(queue);
	if (!ctx) {
		err = -ENOMEM;
		goto exit;
	}
	xnvme_cmd_ctx_set_cb(ctx, on_read, &done);

	err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &rd);
	if (!err) {
		err = xnvme_cmd_pass(
			ctx, buf, (size_t)(nlb + 1) * xnvme_dev_get_geo(dev)->lba_nbytes, NULL, 0);
	}
	if (err) {
		xnvme_queue_put_cmd_ctx(queue, ctx);
		goto exit;
	}

	err = xnvme_queue_drain(queue);
	if (err >= 0) {
		err = done.done ? done.err : -EIO;
	}

exit:
	xnvme_queue_term(queue);

	return err;
}

/**
 * A read of several pages into registered memory lands where one into memory from
 * xnvme_buf_alloc() does
 *
 * The registered memory is filled with a pattern other than the reference's, so a read that did
 * not land in it, or landed only partly, differs.
 */
static int
test_register_read(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t align, reg_nbytes, nbytes = 4 * 4096;
	uint8_t *ref, *buf;
	int err;

	if (geo->mdts_nbytes && (geo->mdts_nbytes < nbytes)) {
		nbytes = geo->mdts_nbytes;
	}
	nbytes -= nbytes % geo->lba_nbytes;
	if (!nbytes) {
		xnvme_cli_pinf("SKIPPED: mdts_nbytes(%u) is below lba_nbytes(%u)",
			       geo->mdts_nbytes, geo->lba_nbytes);
		return 0;
	}

	err = xnvme_buf_get_alignment(dev, &align);
	if (err) {
		xnvme_cli_perr("xnvme_buf_get_alignment()", err);
		return err;
	}
	reg_nbytes = (nbytes + align - 1) & ~(align - 1);
	xnvme_cli_pinf("alignment: %zu, nbytes: %zu, reg_nbytes: %zu", align, nbytes, reg_nbytes);

	ref = xnvme_buf_alloc(dev, nbytes);
	if (!ref) {
		xnvme_cli_perr("xnvme_buf_alloc()", -errno);
		return -errno;
	}
	memset(ref, 0x5A, nbytes);

	buf = xnvme_buf_virt_alloc(align, reg_nbytes);
	if (!buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_virt_alloc()", err);
		goto exit;
	}
	memset(buf, 0xA5, reg_nbytes);

	err = xnvme_buf_register(dev, buf, reg_nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}

	err = read_lbas(dev, (uint16_t)(nbytes / geo->lba_nbytes - 1), ref);
	if (err) {
		xnvme_cli_pinf("FAILED: reading into memory from xnvme_buf_alloc(), err: %d", err);
		goto unregister;
	}
	err = read_lbas(dev, (uint16_t)(nbytes / geo->lba_nbytes - 1), buf);
	if (err) {
		xnvme_cli_pinf("FAILED: reading into registered memory, err: %d", err);
		goto unregister;
	}
	if (memcmp(ref, buf, nbytes)) {
		xnvme_cli_pinf("FAILED: the read into registered memory differs");
		err = -EIO;
	}

unregister:
	if (xnvme_buf_unregister(dev, buf)) {
		xnvme_cli_pinf("FAILED: unregistering");
		err = err ? err : -EIO;
	}

exit:
	xnvme_buf_virt_free(buf);
	xnvme_buf_free(dev, ref);

	if (!err) {
		xnvme_cli_pinf("LGTM: %zu bytes read into registered memory", nbytes);
	}

	return err;
}

/**
 * A read into a small buffer from hipMalloc() lands where one into memory from xnvme_buf_alloc()
 * does
 *
 * ROCm packs allocations below 2 MiB into a shared buffer object one after the other, so the
 * buffer behind the spacer does not start where its dma-buf does. The buffer is filled with a
 * pattern before the read, so a read that landed elsewhere in the object leaves it as it was.
 * The spacer is registered too and given back before the read, so the object has to stay
 * registered for the buffer. A difference is reported with how much of the buffer and of the
 * spacer still hold their fill: a read that landed in the spacer changes it, and one that was
 * lost leaves both.
 */
static int
register_packed(struct xnvme_cli *cli, int (*read_fn)(struct xnvme_dev *, uint16_t, void *))
{
#ifdef XNVME_HIP_ENABLED
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	const uintptr_t object_mask = (2UL << 20) - 1;
	size_t align, reg_nbytes, nbytes = 4 * 4096;
	uint8_t *host_ref = NULL, *host_buf = NULL, *host_spacer = NULL;
	void *spacer = NULL, *buf = NULL, *ref = NULL;
	int registered = 0, spacer_registered = 0;
	int err;

	if (geo->mdts_nbytes && (geo->mdts_nbytes < nbytes)) {
		nbytes = geo->mdts_nbytes;
	}
	nbytes -= nbytes % geo->lba_nbytes;
	if (!nbytes) {
		xnvme_cli_pinf("SKIPPED: mdts_nbytes(%u) is below lba_nbytes(%u)",
			       geo->mdts_nbytes, geo->lba_nbytes);
		return 0;
	}

	err = xnvme_buf_get_alignment(dev, &align);
	if (err) {
		xnvme_cli_perr("xnvme_buf_get_alignment()", err);
		return err;
	}
	reg_nbytes = (nbytes + align - 1) & ~(align - 1);
	xnvme_cli_pinf("alignment: %zu, nbytes: %zu, reg_nbytes: %zu", align, nbytes, reg_nbytes);

	host_ref = malloc(nbytes);
	host_buf = malloc(nbytes);
	host_spacer = malloc(align);
	ref = xnvme_buf_alloc(dev, nbytes);
	if (!host_ref || !host_buf || !host_spacer || !ref) {
		err = -ENOMEM;
		xnvme_cli_perr("allocating the reference", err);
		goto exit;
	}

	if ((hipMalloc(&spacer, align) != hipSuccess) ||
	    (hipMalloc(&buf, reg_nbytes) != hipSuccess) ||
	    (hipMemsetD8(spacer, 0x5A, align) != hipSuccess) ||
	    (hipMemsetD8(buf, 0xA5, reg_nbytes) != hipSuccess)) {
		err = -ENOMEM;
		xnvme_cli_perr("hipMalloc()", err);
		goto exit;
	}
	// A fill of device memory returns before it is done, and can then land after the read
	if (hipStreamSynchronize(NULL) != hipSuccess) {
		err = -EIO;
		xnvme_cli_perr("hipStreamSynchronize()", err);
		goto exit;
	}
	xnvme_cli_pinf("spacer: %p, buf: %p", spacer, buf);
	// ROCm's objects for small allocations are 2 MiB and start on that boundary
	if (!((uintptr_t)buf & object_mask) ||
	    (((uintptr_t)spacer ^ (uintptr_t)buf) & ~object_mask)) {
		err = -EINVAL;
		xnvme_cli_perr("the buffer is not packed behind the spacer in one object", err);
		goto exit;
	}

	err = xnvme_buf_register(dev, spacer, align);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register(spacer)", err);
		goto exit;
	}
	spacer_registered = 1;
	err = xnvme_buf_register(dev, buf, reg_nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	registered = 1;
	spacer_registered = 0;
	err = xnvme_buf_unregister(dev, spacer);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister(spacer)", err);
		goto exit;
	}

	err = read_fn(dev, (uint16_t)(nbytes / geo->lba_nbytes - 1), ref);
	if (err) {
		xnvme_cli_pinf("FAILED: reading into memory from xnvme_buf_alloc(), err: %d", err);
		goto exit;
	}
	err = read_fn(dev, (uint16_t)(nbytes / geo->lba_nbytes - 1), buf);
	if (err) {
		xnvme_cli_pinf("FAILED: reading into registered memory, err: %d", err);
		goto exit;
	}
	// Memory from xnvme_buf_alloc() is the device's or the host's, by the backend
	if ((hipMemcpy(host_ref, ref, nbytes, hipMemcpyDefault) != hipSuccess) ||
	    (hipMemcpyDtoH(host_buf, buf, nbytes) != hipSuccess) ||
	    (hipMemcpyDtoH(host_spacer, spacer, align) != hipSuccess)) {
		err = -EIO;
		xnvme_cli_perr("hipMemcpyDtoH()", err);
		goto exit;
	}
	if (memcmp(host_ref, host_buf, nbytes)) {
		size_t nbuf = 0, nspacer = 0;

		for (size_t i = 0; i < nbytes; ++i) {
			nbuf += host_buf[i] == 0xA5;
		}
		for (size_t i = 0; i < align; ++i) {
			nspacer += host_spacer[i] == 0x5A;
		}
		xnvme_cli_pinf("FAILED: the read into registered memory differs; fill left in "
			       "%zu of %zu bytes of the buffer, %zu of %zu of the spacer",
			       nbuf, nbytes, nspacer, align);
		err = -EIO;
	}

exit:
	if (spacer_registered && xnvme_buf_unregister(dev, spacer)) {
		xnvme_cli_pinf("FAILED: unregistering the spacer");
		err = err ? err : -EIO;
	}
	if (registered && xnvme_buf_unregister(dev, buf)) {
		xnvme_cli_pinf("FAILED: unregistering");
		err = err ? err : -EIO;
	}
	hipFree(buf);
	hipFree(spacer);
	xnvme_buf_free(dev, ref);
	free(host_spacer);
	free(host_buf);
	free(host_ref);

	if (!err) {
		xnvme_cli_pinf("LGTM: %zu bytes read into registered memory", nbytes);
	}

	return err;
#else
	(void)cli;
	(void)read_fn;
	xnvme_cli_pinf("SKIPPED: xNVMe is built without HIP");

	return 0;
#endif
}

static int
test_register_packed(struct xnvme_cli *cli)
{
	return register_packed(cli, read_lbas);
}

static int
test_register_packed_async(struct xnvme_cli *cli)
{
	return register_packed(cli, read_lbas_queued);
}

enum mptr_path {
	MPTR_SYNC,
	MPTR_SYNC_IOV,
	MPTR_QUEUE,
	MPTR_QUEUE_IOV,
	MPTR_NPATHS,
};

static const char *g_mptr_path_names[MPTR_NPATHS] = {"sync", "sync iovec", "queue", "queue iovec"};

/**
 * Write one LBA carrying the given metadata buffer, on the given path
 *
 * @return 0 where the controller accepted it, negative errno where the write
 * was refused, whether by the backend or by the controller.
 */
static int
mptr_write(struct xnvme_dev *dev, enum mptr_path path, void *mbuf, size_t mbuf_nbytes)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	struct xnvme_cmd_ctx sync_ctx = {0};
	struct xnvme_cmd_ctx *ctx = &sync_ctx;
	struct xnvme_cmd_prep_nvm_write_args wr = {
		.nsid = xnvme_dev_get_nsid(dev),
	};
	struct xnvme_queue *queue = NULL;
	struct read_done done = {0};
	struct iovec dvec;
	void *dbuf;
	int err;

	dbuf = xnvme_buf_alloc(dev, geo->lba_nbytes);
	if (!dbuf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(dbuf, 0, geo->lba_nbytes);
	dvec.iov_base = dbuf;
	dvec.iov_len = geo->lba_nbytes;

	if ((path == MPTR_QUEUE) || (path == MPTR_QUEUE_IOV)) {
		err = xnvme_queue_init(dev, 2, 0, &queue);
		if (err) {
			xnvme_cli_perr("xnvme_queue_init()", err);
			goto exit;
		}
		ctx = xnvme_queue_get_cmd_ctx(queue);
		if (!ctx) {
			err = -ENOMEM;
			goto exit;
		}
		xnvme_cmd_ctx_set_cb(ctx, on_read, &done);
	} else {
		xnvme_dev_get_cmd_ctx(dev, ctx);
	}
	err = xnvme_cmd_prep_nvm_write(&ctx->cmd, &wr);
	if (!err && ((path == MPTR_SYNC_IOV) || (path == MPTR_QUEUE_IOV))) {
		err = xnvme_cmd_pass_iov(ctx, &dvec, 1, geo->lba_nbytes, mbuf, mbuf_nbytes);
	} else if (!err) {
		err = xnvme_cmd_pass(ctx, dbuf, geo->lba_nbytes, mbuf, mbuf_nbytes);
	}

	if (queue) {
		if (err) {
			xnvme_queue_put_cmd_ctx(queue, ctx);
			goto exit;
		}
		err = xnvme_queue_drain(queue);
		if (err >= 0) {
			err = done.done ? done.err : -EIO;
		}
	} else if (!err && xnvme_cmd_ctx_cpl_status(ctx)) {
		err = -EIO;
	}

exit:
	if (queue) {
		xnvme_queue_term(queue);
	}
	xnvme_buf_free(dev, dbuf);

	return err;
}

/**
 * A metadata buffer the runtime was never told about must be refused
 *
 * Memory outside the registry translates to zero, so submitting anyway points
 * the controller at physical address zero, which without an IOMMU is host
 * memory it may write.
 *
 * Writes rather than reads on purpose: without the check a write has the
 * controller read address zero where a read has it write there.
 *
 * The registered buffer goes first as a control, on each of the sync and queue
 * paths with a buffer and with a vector. A refusal on its own says nothing,
 * since a namespace carrying no metadata refuses such a write whatever buffer
 * it is given, on any backend; a path that refuses the registered buffer too
 * is not checked.
 */
static int
test_mptr_registration(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	size_t mbuf_nbytes = geo->nbytes_oob ? geo->nbytes_oob : 4096;
	int accepted[MPTR_NPATHS] = {0};
	int rc = 0, err;
	void *mbuf;

	mbuf = xnvme_buf_alloc(dev, mbuf_nbytes);
	if (!mbuf) {
		xnvme_cli_perr("xnvme_buf_alloc(mbuf)", -errno);
		return -errno;
	}

	for (int path = 0; path < MPTR_NPATHS; ++path) {
		accepted[path] = !mptr_write(dev, path, mbuf, mbuf_nbytes);
	}
	xnvme_buf_free(dev, mbuf);

	if (!accepted[MPTR_SYNC]) {
		xnvme_cli_pinf("INCONCLUSIVE: refused with a registered mbuf too");
		xnvme_cli_pinf("the namespace reports nbytes_oob(%u); with none, a write "
			       "carrying an mptr is refused whatever the buffer is",
			       geo->nbytes_oob);
		return -ENOTSUP;
	}

	/* Deliberately not xnvme_buf_alloc(): the whole point is memory the
	 * runtime has no record of */
	mbuf = malloc(mbuf_nbytes);
	if (!mbuf) {
		xnvme_cli_perr("malloc()", -errno);
		return -errno;
	}

	for (int path = 0; path < MPTR_NPATHS; ++path) {
		if (!accepted[path]) {
			xnvme_cli_pinf("SKIPPED: the %s path refused the registered mbuf too",
				       g_mptr_path_names[path]);
			continue;
		}
		err = mptr_write(dev, path, mbuf, mbuf_nbytes);
		if (!err) {
			xnvme_cli_pinf("FAILED: the %s path accepted an unregistered mbuf",
				       g_mptr_path_names[path]);
			rc = -EIO;
			continue;
		}
		xnvme_cli_pinf("LGTM: the %s path refused an unregistered mbuf, err(%d)",
			       g_mptr_path_names[path], err);
	}
	free(mbuf);

	return rc;
}

#ifdef XNVME_HIP_ENABLED
/* The bytes amdgpu keeps in system memory, over the GPUs it drives */
static int
amdgpu_gtt_used(uint64_t *nbytes)
{
	glob_t paths = {0};
	int err = 0;

	*nbytes = 0;

	if (glob("/sys/bus/pci/devices/*/mem_info_gtt_used", 0, NULL, &paths)) {
		return -ENOENT;
	}
	for (size_t i = 0; i < paths.gl_pathc; ++i) {
		uint64_t used = 0;
		FILE *file;

		file = fopen(paths.gl_pathv[i], "r");
		if (!file || (fscanf(file, "%" SCNu64, &used) != 1)) {
			err = -EIO;
		}
		if (file) {
			fclose(file);
		}
		*nbytes += used;
	}
	globfree(&paths);

	return err;
}
#endif

/**
 * Memory from hipMalloc() stays in the GPU when it is registered
 *
 * amdgpu moves a buffer to system memory when it is imported on behalf of a device that cannot
 * reach the GPU over PCI, and the controller then reads into host memory. The driver counts
 * what it keeps in system memory, so a buffer that moved shows as its size added to that count.
 * Before Linux 6.15 amdgpu moves every buffer that an importer pins, and this case fails there.
 */
static int
test_register_placement(struct xnvme_cli *cli)
{
#ifdef XNVME_HIP_ENABLED
	struct xnvme_dev *dev = cli->args.dev;
	const size_t nbytes = 64UL << 20;
	uint64_t before = 0, after = 0;
	void *buf = NULL;
	int err;

	if (hipMalloc(&buf, nbytes) != hipSuccess) {
		err = -ENOMEM;
		xnvme_cli_perr("hipMalloc()", err);
		return err;
	}

	err = amdgpu_gtt_used(&before);
	if (err) {
		xnvme_cli_perr("amdgpu_gtt_used()", err);
		goto exit;
	}
	err = xnvme_buf_register(dev, buf, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	err = amdgpu_gtt_used(&after);
	if (err) {
		xnvme_cli_perr("amdgpu_gtt_used()", err);
	} else if ((after > before) && (after - before >= nbytes / 2)) {
		xnvme_cli_pinf("FAILED: amdgpu's system memory grew by %" PRIu64
			       " while registering %zu bytes",
			       after - before, nbytes);
		err = -EIO;
	}
	if (xnvme_buf_unregister(dev, buf)) {
		xnvme_cli_pinf("FAILED: unregistering");
		err = err ? err : -EIO;
	}

exit:
	hipFree(buf);

	if (!err) {
		xnvme_cli_pinf("LGTM: amdgpu's system memory did not grow by the %zu bytes",
			       nbytes);
	}

	return err;
#else
	(void)cli;
	xnvme_cli_pinf("SKIPPED: xNVMe is built without HIP");

	return 0;
#endif
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"mem_map_unmap",
		"Register and unregister a buffer 'count' times of size [1, 2^count]",
		"Register and unregister a buffer 'count' times of size [1, 2^count]",
		test_mem_map_unmap,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LREQ},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"register_counted",
		"Register memory from xnvme_buf_alloc() and a range within a registered one",
		"Register memory from xnvme_buf_alloc() and a range within a registered one",
		test_register_counted,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"register_read",
		"Read several pages into registered memory and compare",
		"Read several pages into registered memory and compare",
		test_register_read,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"register_packed",
		"Read into device memory packed behind another allocation and compare",
		"Read into device memory packed behind another allocation and compare",
		test_register_packed,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"register_packed_async",
		"Read through a queue into device memory packed behind another allocation and "
		"compare",
		"Read through a queue into device memory packed behind another allocation and "
		"compare",
		test_register_packed_async,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
	{
		"mptr_registration",
		"Refuse a metadata buffer the registry has no record of",
		"Refuse a metadata buffer the registry has no record of",
		test_mptr_registration,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
	{
		"register_placement",
		"Register memory from hipMalloc() and check that it stays in the GPU",
		"Register memory from hipMalloc() and check that it stays in the GPU",
		test_register_placement,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test xNVMe registering memory",
	.descr_short = "Test xNVMe registering memory",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
