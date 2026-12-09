// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Read into VRAM from the CPU, on a queue whose completions the controller writes to VRAM
 *
 * xnvme_cuda_mirror_create() fills 'cq' and 'cq_mirror' of the queue's options: the controller
 * writes completions beside the payloads in VRAM, and a kernel copies them to host memory where
 * the CPU reaps them. The CPU reads ROUNDS x QDEPTH logical blocks from LBA 0 and compares the
 * data with what synchronous reads return. Plain C: only libxnvme-cuda needs nvcc.
 *
 * Usage: xnvme-example-cuda-assisted <pci-id>
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cuda.h>
#include <libxnvme.h>
#include <xnvme_cuda.h>

#define QDEPTH 64
#define ROUNDS 8
#define VRAM_NBYTES (2 * 1024 * 1024)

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

/* The PCI address of the GPU of the current context, as struct xnvme_mem_info encodes it */
static int
gpu_owner(uint32_t *owner)
{
	unsigned int domain, bus, device, function;
	char bdf[32] = {0};
	CUdevice cu_dev;

	if (cuCtxGetDevice(&cu_dev) || cuDeviceGetPCIBusId(bdf, sizeof(bdf), cu_dev) ||
	    (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus, &device, &function) != 4)) {
		return -ENODEV;
	}
	*owner = (domain << 16) | (bus << 8) | (device << 3) | function;

	return 0;
}

static int
usage(const char *name, int err)
{
	printf("Usage: %s <pci-id>\n\n"
	       "Read %d x %d LBAs into VRAM on a queue whose completions the controller writes to "
	       "VRAM, and compare with synchronous reads\n",
	       name, ROUNDS, QDEPTH);

	return err;
}

int
main(int argc, char **argv)
{
	struct xnvme_opts opts = {0};
	struct xnvme_queue_opts qopts = {.capacity = QDEPTH};
	struct xnvme_dev *dev = NULL;
	struct xnvme_cuda_mirror *mirror = NULL;
	struct xnvme_queue *queue = NULL;
	char *got = NULL, *want = NULL;
	CUcontext ctx = NULL;
	CUdevice cu_dev;
	CUdeviceptr vram = 0;
	uint64_t completed = 0;
	uint32_t nsid;
	size_t lba, nbytes;
	int registered = 0, err;

	if (argc < 2) {
		return usage(argv[0], 1);
	}
	if (!strcmp(argv[1], "--help")) {
		return usage(argv[0], 0);
	}

	xnvme_opts_set_defaults(&opts);
	snprintf(opts.be, sizeof(opts.be), "%s", "upcie");
	err = xnvme_dev_open_uri(argv[1], &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		return 1;
	}
	nsid = xnvme_dev_get_nsid(dev);
	lba = xnvme_dev_get_geo(dev)->lba_nbytes;
	nbytes = (size_t)ROUNDS * QDEPTH * lba;
	if (nbytes > VRAM_NBYTES) {
		fprintf(stderr,
			"FAILED: an LBA of %zu bytes is larger than this example handles\n", lba);
		err = -EINVAL;
		goto exit;
	}

	// [payload]
	{
		struct xnvme_mem_info mem = {0};
		int fd = -1;

		if (cuInit(0) || cuDeviceGet(&cu_dev, 0) ||
		    cuDevicePrimaryCtxRetain(&ctx, cu_dev) || cuCtxSetCurrent(ctx) ||
		    cuMemAlloc(&vram, VRAM_NBYTES) ||
		    cuMemGetHandleForAddressRange(&fd, vram, VRAM_NBYTES,
						  CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0)) {
			fprintf(stderr, "FAILED: allocating and exporting VRAM\n");
			err = -ENOMEM;
			goto exit;
		}
		err = gpu_owner(&mem.owner);
		mem.kind = XNVME_MEM_KIND_DEVICE;
		mem.va = (uint64_t)vram;
		mem.nbytes = VRAM_NBYTES;
		mem.dmabuf_fd = fd;
		err = err ? err : xnvme_buf_register_dmabuf(dev, &mem);
		close(fd);
		if (err) {
			xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
			goto exit;
		}
		registered = 1;
	}
	// [payload]

	got = malloc(nbytes);
	want = xnvme_buf_alloc(dev, nbytes);
	if (!got || !want) {
		err = -ENOMEM;
		goto exit;
	}

	// [queue]
	err = xnvme_cuda_mirror_create(dev, &qopts, &mirror);
	if (err) {
		xnvme_cli_perr("xnvme_cuda_mirror_create()", err);
		goto exit;
	}
	err = xnvme_queue_create(dev, &qopts, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_create()", err);
		goto exit;
	}
	xnvme_queue_set_cb(queue, cb_count, &completed);
	// [queue]

	for (uint64_t round = 0; round < ROUNDS && !err; ++round) {
		for (uint64_t i = 0; i < QDEPTH && !err; ++i) {
			struct xnvme_cmd_ctx *cctx = xnvme_queue_get_cmd_ctx(queue);
			uint64_t slba = round * QDEPTH + i;

			err = read_lba(cctx, nsid, slba, (char *)vram + slba * lba, lba);
			if (err) {
				xnvme_cli_perr("submitting a read", err);
				xnvme_queue_put_cmd_ctx(queue, cctx);
			}
		}
		if (!err) {
			err = xnvme_queue_drain(queue);
			err = err < 0 ? err : 0;
		}
	}
	if (err) {
		goto exit;
	}
	if (completed != ROUNDS * QDEPTH) {
		fprintf(stderr, "FAILED: %" PRIu64 " of %d reads completed\n", completed,
			ROUNDS * QDEPTH);
		err = -EIO;
		goto exit;
	}

	if (cuMemcpyDtoH(got, vram, nbytes)) {
		fprintf(stderr, "FAILED: copying the payloads from VRAM\n");
		err = -EIO;
		goto exit;
	}
	for (uint64_t i = 0; i < ROUNDS * QDEPTH; ++i) {
		struct xnvme_cmd_ctx sctx = {0};

		xnvme_dev_get_cmd_ctx(dev, &sctx);
		err = read_lba(&sctx, nsid, i, want + i * lba, lba);
		if (err || xnvme_cmd_ctx_cpl_status(&sctx)) {
			xnvme_cli_perr("reading synchronously", err ? err : -EIO);
			err = err ? err : -EIO;
			goto exit;
		}
	}
	if (memcmp(got, want, nbytes)) {
		fprintf(stderr, "FAILED: the data read into VRAM differs\n");
		err = -EIO;
		goto exit;
	}
	printf("OK: %d x %d reads into VRAM, completions through VRAM, match synchronous reads\n",
	       ROUNDS, QDEPTH);

exit:
	if (queue) {
		int qerr = xnvme_queue_delete(queue);

		err = err ? err : qerr;
	}
	if (mirror) {
		int merr = xnvme_cuda_mirror_delete(dev, mirror);

		err = err ? err : merr;
	}
	if (registered) {
		xnvme_buf_unregister(dev, (void *)vram);
	}
	if (vram) {
		cuMemFree(vram);
	}
	if (ctx) {
		cuDevicePrimaryCtxRelease(cu_dev);
	}
	xnvme_buf_free(dev, want);
	free(got);
	xnvme_dev_close(dev);

	return err ? 1 : 0;
}
