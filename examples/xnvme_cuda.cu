// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libxnvme.h>

/**
 * GPU-resident NVMe IO example
 *
 * Demonstrates how to use the libxnvme_cuda API to submit NVMe read commands
 * from a CUDA kernel using a GPU-resident queue pair. With --fail-at <k>, the
 * read of thread k lies past the end of the namespace, and the example checks
 * that thread k, and no other, gets the error. With --fail-with compare, the
 * read of thread k is instead a Compare of 0xA5 bytes, which fails with a
 * Status Code Type other than zero unless the block holds the same bytes; on a
 * controller that does not support Compare, the example exits with an error.
 *
 * With --rounds <n>, the kernel submits the batch n times on the same queue, so the queue wraps.
 *
 * Usage: xnvme-example-cuda <pci-id> [homi-id] [--sq-hostmem] [--fail-at <k>] [--rounds <n>]
 *                           [--fail-with range|compare]
 *   e.g: xnvme-example-cuda 0000:01:00.0
 */

// [kernel]
__global__ static void
xnvme_cuda_io_kernel(struct xnvme_cuda_queue *qp, union xnvme_cmd_sqe *cmds, size_t batch_size,
		     unsigned rounds, int *errors)
{
	size_t tid = threadIdx.x;
	int first = 0;

	for (unsigned round = 0; round < rounds; ++round) {
		int err = xnvme_cuda_cmd_io(qp, &cmds[tid], tid, batch_size);

		if (!round) {
			first = err;
		} else if (err != first) {
			/* A command must complete the same way in every round */
			first = -EIO;
		}
	}
	/* kernels cannot return values to the host directly, populate err array */
	errors[tid] = first;
}
// [kernel]

static void
usage(const char *prog)
{
	printf("Usage: %s <pci-id> [<homi-id>] [--sq-hostmem] [--fail-at <k>] [--rounds <n>] "
	       "[--fail-with range|compare]\n\n"
	       "Read with commands a CUDA kernel submits on a GPU-resident queue, as a client of "
	       "the homi server <homi-id> when given, with the submission queue in host memory "
	       "with --sq-hostmem, with the read of thread <k> past the end of the namespace with "
	       "--fail-at, or a Compare of 0xA5 bytes with the block with --fail-with compare, "
	       "and submitting the batch <n> times with --rounds\n",
	       prog);
}

/* Parse a decimal or 0x-prefixed value in [0, max]; returns -EINVAL otherwise */
static int
parse_ulong(const char *str, unsigned long max, unsigned long *val)
{
	char *end = NULL;

	if (!*str || (*str == '-')) {
		return -EINVAL;
	}
	errno = 0;
	*val = strtoul(str, &end, (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) ? 16 : 10);
	if (errno || *end || (*val > max)) {
		return -EINVAL;
	}

	return 0;
}

/* The status of a Compare Failure: Status Code Type 2h, Status Code 85h */
#define STATUS_COMPARE_FAILURE ((0x2 << 8) | 0x85)

// [host]
int
main(int argc, char **argv)
{
	struct xnvme_opts opts = {};
	struct xnvme_dev *dev = NULL;
	union xnvme_cmd_sqe *h_cmds = NULL, *d_cmds = NULL;
	struct xnvme_cuda_queue *gpu_queue = NULL;
	uint64_t phys;
	uint32_t nsid;
	size_t qdepth, lba_nbytes;
	char *buf = NULL;
	int *h_errors = NULL, *d_errors = NULL;
	cudaError_t cerr;
	const char *args[2] = {NULL, NULL};
	int nargs = 0, qopts = 0;
	long fail_at = -1;
	uint64_t slba;
	unsigned rounds = 1;
	int compare = 0;
	int err = 0;

	xnvme_opts_set_defaults(&opts);

	qdepth = 64;

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else if (!strcmp(argv[i], "--sq-hostmem")) {
			qopts |= XNVME_QUEUE_SQ_HOSTMEM;
		} else if (!strcmp(argv[i], "--fail-with")) {
			if ((i + 1 == argc) ||
			    (strcmp(argv[i + 1], "range") && strcmp(argv[i + 1], "compare"))) {
				fprintf(stderr, "Invalid or missing value for %s\n", argv[i]);
				usage(argv[0]);
				return 1;
			}
			compare = !strcmp(argv[++i], "compare");
		} else if (!strcmp(argv[i], "--fail-at") || !strcmp(argv[i], "--rounds")) {
			int is_fail_at = !strcmp(argv[i], "--fail-at");
			unsigned long max = is_fail_at ? qdepth - 1 : UINT_MAX;
			unsigned long val;

			if ((i + 1 == argc) || parse_ulong(argv[i + 1], max, &val)) {
				fprintf(stderr, "Invalid or missing value for %s\n", argv[i]);
				usage(argv[0]);
				return 1;
			}
			if (is_fail_at) {
				fail_at = (long)val;
			} else {
				rounds = (unsigned)val;
			}
			++i;
		} else if (!strncmp(argv[i], "--", 2) || nargs == 2) {
			fprintf(stderr, "Unexpected argument: %s\n", argv[i]);
			usage(argv[0]);
			return 1;
		} else {
			args[nargs++] = argv[i];
		}
	}
	if (!nargs || !rounds) {
		usage(argv[0]);
		return 1;
	}

	snprintf(opts.be, sizeof(opts.be), "%s", "upcie-cuda");
	if (nargs > 1) {
		unsigned long homi_id;

		if (parse_ulong(args[1], UINT32_MAX, &homi_id)) {
			fprintf(stderr, "Invalid homi-id: %s\n", args[1]);
			return 1;
		}
		opts.homi_id = (uint32_t)homi_id;
	}
	err = xnvme_dev_open_uri(args[0], &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		return err;
	}

	/*
	 * qdepth, set before the arguments are parsed, is both the CUDA block
	 * dimension and the NVMe queue depth.
	 * Pass it as batch_size to the kernel to make all threads active.
	 * To submit a partial batch, pass a smaller value as batch_size;
	 * threads with tid >= batch_size participate in barriers but do not
	 * submit or reap a command.
	 */
	lba_nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	nsid = xnvme_dev_get_nsid(dev);
	if (compare && (fail_at >= 0) &&
	    !xnvme_bits_get(xnvme_dev_get_ctrlr(dev)->oncs,
			    XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMCMPS)) {
		err = -ENOTSUP;
		xnvme_cli_perr("the controller does not support Compare", err);
		goto exit;
	}

	buf = (char *)xnvme_buf_alloc(dev, qdepth * lba_nbytes);
	if (!buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	/* The Compare of --fail-with compare fails unless the block holds 0xA5 bytes */
	cerr = cudaMemset(buf, 0xA5, qdepth * lba_nbytes);
	if (cerr != cudaSuccess) {
		err = -EIO;
		xnvme_cli_perr("cudaMemset(buf)", err);
		goto exit;
	}

	/* Prepare one command per thread with physical PRP addresses */
	h_cmds = (union xnvme_cmd_sqe *)calloc(qdepth, sizeof(*h_cmds));
	if (!h_cmds) {
		err = -errno;
		xnvme_cli_perr("calloc(h_cmds)", err);
		goto exit;
	}

	for (size_t i = 0; i < qdepth; i++) {
		xnvme_buf_vtophys(dev, buf + i * lba_nbytes, &phys);

		h_cmds[i].common.cdw0 = xnvme_bits_set(
			h_cmds[i].common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
			XNVME_SPEC_NVM_READ_OPCODE);
		/* An LBA past the end of the namespace, which the controller fails */
		slba = (((long)i == fail_at) && !compare) ? xnvme_dev_get_ns(dev)->nsze : i;
		h_cmds[i].common.cdw10 = (uint32_t)slba;
		h_cmds[i].common.cdw11 = (uint32_t)(slba >> 32);
		if (((long)i == fail_at) && compare) {
			h_cmds[i].common.cdw0 =
				xnvme_bits_set(h_cmds[i].common.cdw0,
					       XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
					       XNVME_SPEC_NVM_COMPARE_OPCODE);
		}
		h_cmds[i].common.nsid = nsid;
		h_cmds[i].common.dptr.prp1_prp2.prp1 = phys;
		/* nlb is zero-based; 0 means 1 LBA */
		h_cmds[i].common.cdw12 =
			xnvme_bits_set(h_cmds[i].common.cdw12, XNVME_SPEC_NVM_READ_CDW12_NLB, 0);
	}

	/* Copy commands to device memory before passing to the kernel */
	cerr = cudaMalloc((void **)&d_cmds, qdepth * sizeof(*d_cmds));
	if (cerr) {
		xnvme_cli_perr("cudaMalloc(d_cmds), cudaError_t: %d", cerr);
		err = -ENOMEM;
		goto exit;
	}
	cudaMemcpy(d_cmds, h_cmds, qdepth * sizeof(*d_cmds), cudaMemcpyHostToDevice);

	/* Allocate a per-thread error buffer so the kernel can report failures */
	cerr = cudaMalloc((void **)&d_errors, qdepth * sizeof(int));
	if (cerr) {
		xnvme_cli_perr("cudaMalloc(d_errors), cudaError_t: %d", cerr);
		err = -ENOMEM;
		goto exit;
	}
	cudaMemset(d_errors, 0, qdepth * sizeof(int));

	err = xnvme_cuda_queue_create(dev, qdepth, qopts, &gpu_queue);
	if (err) {
		xnvme_cli_perr("xnvme_cuda_queue_create()", err);
		goto exit;
	}

	xnvme_cuda_io_kernel<<<1, qdepth>>>(gpu_queue, d_cmds, qdepth, rounds, d_errors);
	cerr = cudaGetLastError();
	if (cerr != cudaSuccess) {
		fprintf(stderr, "kernel launch failed: %s\n", cudaGetErrorString(cerr));
		err = -EIO;
		goto exit;
	}
	cerr = cudaDeviceSynchronize();
	if (cerr != cudaSuccess) {
		fprintf(stderr, "kernel failed: %s\n", cudaGetErrorString(cerr));
		err = -EIO;
		goto exit;
	}

	h_errors = (int *)calloc(qdepth, sizeof(int));
	if (!h_errors) {
		err = -errno;
		xnvme_cli_perr("calloc(h_errors)", err);
		goto exit;
	}
	cudaMemcpy(h_errors, d_errors, qdepth * sizeof(int), cudaMemcpyDeviceToHost);

	for (size_t i = 0; i < qdepth; i++) {
		int expected = ((long)i != fail_at) ? 0
			       : compare ? STATUS_COMPARE_FAILURE
					 : XNVME_SPEC_NVM_GENERIC_COMMAND_STATUS_LBA_OUT_OF_RANGE;

		if (h_errors[i] != expected) {
			fprintf(stderr, "thread %zu: status %d, expected %d\n", i, h_errors[i],
				expected);
			err = -EIO;
		}
	}
	if (!err) {
		printf("OK: %u round(s) of %zu GPU-submitted NVMe reads completed%s\n", rounds,
		       qdepth,
		       (fail_at < 0) ? ""
		       : compare     ? ", and only the Compare failed"
				     : ", and only the read past the end failed");
	}

exit:
	if (gpu_queue) {
		xnvme_cuda_queue_destroy(dev, gpu_queue);
	}
	cudaFree(d_errors);
	cudaFree(d_cmds);
	free(h_errors);
	free(h_cmds);
	xnvme_buf_free(dev, buf);
	xnvme_dev_close(dev);

	return err;
}
// [host]
