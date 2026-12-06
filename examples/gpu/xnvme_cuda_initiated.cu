// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Read from a CUDA kernel that submits on a queue pair in VRAM, into VRAM
 *
 * The kernel reads ROUNDS x QDEPTH logical blocks from LBA 0, a block per thread and round,
 * through a queue from xnvme_cuda_queue_create(), building each command with the functions of
 * xnvme_aisio/xnvme_aisio.h. The host gives the kernel the bus address of each payload, from
 * xnvme_buf_vtophys(), and compares the data with what synchronous reads from the CPU return.
 *
 * Usage: xnvme-example-cuda-initiated <pci-id>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cuda.h>
#include <cuda_runtime.h>
#include <libxnvme.h>
#include <xnvme_cuda.h>

#define QDEPTH 64
#define ROUNDS 8
#define VRAM_NBYTES (2 * 1024 * 1024)
#define TIMEOUT_NS (10ULL * 1000 * 1000 * 1000)

// [kernel]
__global__ static void
read_kernel(struct xnvme_aisio_queue *queue, const uint64_t *prps, uint32_t nsid, int *errors)
{
	uint32_t tid = threadIdx.x;

	for (uint32_t round = 0; round < ROUNDS; ++round) {
		uint64_t slba = round * QDEPTH + tid;
		struct xnvme_aisio_sqe sqe;
		int err;

		xnvme_aisio_sqe_rw(&sqe, XNVME_AISIO_OPC_READ, 0, nsid, slba, 1, prps[slba], 0);
		err = xnvme_aisio_io_group(queue, &sqe, tid, QDEPTH, TIMEOUT_NS);

		if (err && !errors[tid]) {
			errors[tid] = err;
		}
	}
}
// [kernel]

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
	       "Read %d x %d LBAs into VRAM from a CUDA kernel on a queue pair in VRAM, and "
	       "compare "
	       "with synchronous reads\n",
	       name, ROUNDS, QDEPTH);

	return err;
}

int
main(int argc, char **argv)
{
	struct xnvme_opts opts = {};
	struct xnvme_dev *dev = NULL;
	struct xnvme_aisio_queue *queue = NULL;
	uint64_t *prps = NULL, *d_prps = NULL;
	int *errors = NULL, *d_errors = NULL;
	char *got = NULL, *want = NULL;
	CUdeviceptr vram = 0;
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
	lba = xnvme_dev_get_geo(dev)->lba_nbytes;
	nbytes = (size_t)ROUNDS * QDEPTH * lba;
	if (lba > 4096 || nbytes > VRAM_NBYTES) {
		fprintf(stderr,
			"FAILED: an LBA of %zu bytes is larger than this example handles\n", lba);
		err = -EINVAL;
		goto exit;
	}

	// [payload]
	{
		struct xnvme_mem_info mem = {};
		int fd = -1;

		cudaFree(0);
		if (cuMemAlloc(&vram, VRAM_NBYTES) ||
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

	prps = (uint64_t *)calloc(ROUNDS * QDEPTH, sizeof(*prps));
	errors = (int *)calloc(QDEPTH, sizeof(int));
	got = (char *)malloc(nbytes);
	want = (char *)xnvme_buf_alloc(dev, nbytes);
	if (!prps || !errors || !got || !want) {
		err = -ENOMEM;
		goto exit;
	}
	for (uint64_t i = 0; i < ROUNDS * QDEPTH; ++i) {
		err = xnvme_buf_vtophys(dev, (char *)vram + i * lba, &prps[i]);
		if (err) {
			xnvme_cli_perr("xnvme_buf_vtophys()", err);
			goto exit;
		}
	}

	if (cudaMalloc((void **)&d_prps, ROUNDS * QDEPTH * sizeof(*prps)) ||
	    cudaMalloc((void **)&d_errors, QDEPTH * sizeof(int)) ||
	    cudaMemcpy(d_prps, prps, ROUNDS * QDEPTH * sizeof(*prps), cudaMemcpyHostToDevice) ||
	    cudaMemset(d_errors, 0, QDEPTH * sizeof(int)) ||
	    cudaMemset((void *)vram, 0xa5, nbytes)) {
		fprintf(stderr, "FAILED: preparing device memory\n");
		err = -ENOMEM;
		goto exit;
	}

	// [queue]
	err = xnvme_cuda_queue_create(dev, QDEPTH, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_cuda_queue_create()", err);
		goto exit;
	}
	read_kernel<<<1, QDEPTH>>>(queue, d_prps, xnvme_dev_get_nsid(dev), d_errors);
	if (cudaDeviceSynchronize() != cudaSuccess) {
		fprintf(stderr, "FAILED: the kernel: %s\n",
			cudaGetErrorString(cudaGetLastError()));
		err = -EIO;
		goto exit;
	}
	// [queue]

	cudaMemcpy(errors, d_errors, QDEPTH * sizeof(int), cudaMemcpyDeviceToHost);
	for (int i = 0; i < QDEPTH; ++i) {
		if (errors[i]) {
			fprintf(stderr, "FAILED: thread %d: %d\n", i, errors[i]);
			err = -EIO;
		}
	}
	if (err) {
		goto exit;
	}

	cudaMemcpy(got, (void *)vram, nbytes, cudaMemcpyDeviceToHost);
	for (uint64_t i = 0; i < ROUNDS * QDEPTH; ++i) {
		struct xnvme_cmd_prep_nvm_read_args rd = {};
		struct xnvme_cmd_ctx ctx = {};

		rd.nsid = xnvme_dev_get_nsid(dev);
		rd.slba = i;
		xnvme_dev_get_cmd_ctx(dev, &ctx);
		err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
		err = err ? err : xnvme_cmd_pass(&ctx, want + i * lba, lba, NULL, 0);
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			xnvme_cli_perr("reading synchronously", err ? err : -EIO);
			err = err ? err : -EIO;
			goto exit;
		}
	}
	if (memcmp(got, want, nbytes)) {
		fprintf(stderr, "FAILED: the data read by the kernel differs\n");
		err = -EIO;
		goto exit;
	}
	printf("OK: %d x %d reads submitted by a CUDA kernel match synchronous reads\n", ROUNDS,
	       QDEPTH);

exit:
	if (queue) {
		int qerr = xnvme_cuda_queue_delete(dev, queue);

		err = err ? err : qerr;
	}
	if (registered) {
		xnvme_buf_unregister(dev, (void *)vram);
	}
	if (vram) {
		cuMemFree(vram);
	}
	cudaFree(d_errors);
	cudaFree(d_prps);
	xnvme_buf_free(dev, want);
	free(got);
	free(errors);
	free(prps);
	xnvme_dev_close(dev);

	return err ? 1 : 0;
}
