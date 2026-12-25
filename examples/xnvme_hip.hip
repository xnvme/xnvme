// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <hip/hip_runtime.h>
#include <libxnvme.h>

/**
 * The Starting LBA of a read, write or compare command, dwords 10 and 11
 */
static inline __host__ __device__ uint64_t
sqe_get_slba(const union xnvme_cmd_sqe *cmd)
{
	return ((uint64_t)cmd->common.cdw11 << 32) | cmd->common.cdw10;
}

/**
 * Set the Starting LBA of a read, write or compare command, dwords 10 and 11
 */
static inline __host__ __device__ void
sqe_set_slba(union xnvme_cmd_sqe *cmd, uint64_t slba)
{
	cmd->common.cdw10 = (uint32_t)slba;
	cmd->common.cdw11 = (uint32_t)(slba >> 32);
}

/**
 * GPU-resident NVMe IO example for HIP
 *
 * Demonstrates how to use the libxnvme_hip API to submit NVMe commands from a HIP kernel using a
 * GPU-resident queue pair, and compares what the kernel read with what synchronous reads from the
 * CPU return. With --write, the kernel first writes a pattern, which the reads must return. With
 * --rounds, each kernel submits its batch that many times, which wraps the queues. With
 * --sq-hostmem, the Submission Queue is in host memory, XNVME_QUEUE_SQ_HOSTMEM. With
 * --fail-at <k>, the command of thread k lies past the end of the namespace, and the example
 * checks that thread k, and no other, gets the error, which the controller may post out of order.
 * With --fail-with compare, the read of thread k is instead a Compare with data that differs
 * from the block, which fails with a Status Code Type other than zero; on a controller that does
 * not support Compare, the example exits with an error.
 *
 * Usage: xnvme-example-hip <pci-id> [homi-id] [--sq-hostmem] [--write] [--rounds <n>]
 *                          [--fail-at <k>] [--fail-with range|compare]
 *   e.g: xnvme-example-hip 0000:01:00.0
 */

// [kernel]
__global__ static void
xnvme_hip_io_kernel(struct xnvme_hip_queue *qp, union xnvme_cmd_sqe *cmds, size_t batch_size,
		    unsigned rounds, int *errors)
{
	size_t tid = threadIdx.x;

	/* Every thread takes part in every round, since xnvme_hip_cmd_io() synchronises the block;
	 * kernels cannot return values to the host directly, so the first error goes to 'errors'
	 */
	for (unsigned r = 0; r < rounds; ++r) {
		int err = xnvme_hip_cmd_io(qp, &cmds[tid], tid, batch_size);

		if (err && !errors[tid]) {
			errors[tid] = err;
		}
	}
}
// [kernel]

/* Reads the same blocks from the CPU into 'want', and compares them with 'got' and, when given,
 * with the 'pattern' written to them */
static int
compare_with_sync_reads(struct xnvme_dev *dev, const char *got, const char *pattern, size_t qdepth,
			size_t lba_nbytes, long fail_at)
{
	size_t nbytes = qdepth * lba_nbytes;
	char *want = NULL, *got_host = NULL, *want_host = NULL;
	int err = 0;

	want = (char *)xnvme_buf_alloc(dev, nbytes);
	got_host = (char *)calloc(1, nbytes);
	want_host = (char *)calloc(1, nbytes);
	if (!want || !got_host || !want_host) {
		err = -ENOMEM;
		xnvme_cli_perr("allocating the buffers to compare", err);
		goto exit;
	}
	/* Unlike the kernel's buffer, so a read that lands nowhere does not compare equal */
	if (hipMemset(want, 0x5A, nbytes) != hipSuccess) {
		err = -EIO;
		xnvme_cli_perr("hipMemset(want)", err);
		goto exit;
	}

	for (size_t i = 0; i < qdepth; i++) {
		struct xnvme_cmd_prep_nvm_read_args args = {};
		struct xnvme_cmd_ctx ctx = {};

		args.nsid = xnvme_dev_get_nsid(dev);
		args.slba = i;
		xnvme_dev_get_cmd_ctx(dev, &ctx);
		err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
		if (!err) {
			err = xnvme_cmd_pass(&ctx, want + i * lba_nbytes, lba_nbytes, NULL, 0);
		}
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			err = err ? err : -EIO;
			xnvme_cli_perr("reading a block", err);
			goto exit;
		}
	}

	if (hipMemcpy(got_host, got, nbytes, hipMemcpyDeviceToHost) != hipSuccess ||
	    hipMemcpy(want_host, want, nbytes, hipMemcpyDeviceToHost) != hipSuccess) {
		err = -EIO;
		xnvme_cli_perr("hipMemcpy()", err);
		goto exit;
	}
	if (fail_at >= 0) {
		/* The kernel read nothing into the slot of the failed command, and wrote nothing
		 * to its block */
		size_t off = (size_t)fail_at * lba_nbytes;

		if (pattern) {
			memcpy(want_host + off, pattern + off, lba_nbytes);
		}
		memcpy(got_host + off, want_host + off, lba_nbytes);
	}
	if (memcmp(got_host, want_host, nbytes)) {
		fprintf(stderr,
			"FAILED: the data the kernel read differs from synchronous reads\n");
		err = -EIO;
	}
	if (pattern && memcmp(want_host, pattern, nbytes)) {
		fprintf(stderr, "FAILED: synchronous reads differ from the pattern written\n");
		err = -EIO;
	}

exit:
	free(want_host);
	free(got_host);
	xnvme_buf_free(dev, want);

	return err;
}

/* The status of a Compare Failure: Status Code Type 2h, Status Code 85h */
#define STATUS_COMPARE_FAILURE ((0x2 << 8) | 0x85)

/* Submits 'opcode' for every command of the batch, 'rounds' times, from one HIP kernel; with
 * 'compare', thread 'fail_at' submits a Compare in place of a read */
static int
run_kernel(struct xnvme_hip_queue *gpu_queue, union xnvme_cmd_sqe *h_cmds,
	   union xnvme_cmd_sqe *d_cmds, size_t qdepth, uint8_t opcode, unsigned rounds,
	   long fail_at, int compare, int *d_errors)
{
	int fail_status = XNVME_SPEC_NVM_GENERIC_COMMAND_STATUS_LBA_OUT_OF_RANGE;

	int h_errors[64] = {0};
	hipError_t herr;
	int err = 0;

	for (size_t i = 0; i < qdepth; i++) {
		h_cmds[i].common.cdw0 = (uint32_t)xnvme_bits_set(
			h_cmds[i].common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
			opcode);
	}
	if (compare && (fail_at >= 0)) {
		if (opcode != XNVME_SPEC_NVM_READ_OPCODE) {
			fail_status = 0;
		} else {
			h_cmds[fail_at].common.cdw0 = (uint32_t)xnvme_bits_set(
				h_cmds[fail_at].common.cdw0,
				XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
				XNVME_SPEC_NVM_COMPARE_OPCODE);
			fail_status = STATUS_COMPARE_FAILURE;
		}
	}
	if (hipMemcpy(d_cmds, h_cmds, qdepth * sizeof(*d_cmds), hipMemcpyHostToDevice) !=
		    hipSuccess ||
	    hipMemset(d_errors, 0, qdepth * sizeof(int)) != hipSuccess) {
		xnvme_cli_perr("preparing the kernel", -EIO);
		return -EIO;
	}

	xnvme_hip_io_kernel<<<1, qdepth>>>(gpu_queue, d_cmds, qdepth, rounds, d_errors);
	herr = hipGetLastError();
	if (herr != hipSuccess) {
		fprintf(stderr, "kernel launch failed: %s\n", hipGetErrorString(herr));
		return -EIO;
	}
	herr = hipDeviceSynchronize();
	if (herr != hipSuccess) {
		fprintf(stderr, "kernel failed: %s\n", hipGetErrorString(herr));
		return -EIO;
	}
	herr = hipMemcpy(h_errors, d_errors, qdepth * sizeof(int), hipMemcpyDeviceToHost);
	if (herr != hipSuccess) {
		fprintf(stderr, "hipMemcpy(h_errors): %s\n", hipGetErrorString(herr));
		return -EIO;
	}
	for (size_t i = 0; i < qdepth; i++) {
		int expected = ((long)i == fail_at) ? fail_status : 0;

		if (h_errors[i] != expected) {
			fprintf(stderr, "thread %zu: status %d, expected %d\n", i, h_errors[i],
				expected);
			err = -EIO;
		}
	}

	return err;
}

// [host]
int
main(int argc, char **argv)
{
	struct xnvme_opts opts = {};
	struct xnvme_dev *dev = NULL;
	union xnvme_cmd_sqe *h_cmds = NULL, *d_cmds = NULL;
	struct xnvme_hip_queue *gpu_queue = NULL;
	uint64_t phys;
	uint32_t nsid;
	size_t qdepth, lba_nbytes;
	char *buf = NULL, *pattern = NULL;
	int *d_errors = NULL;
	hipError_t herr;
	const char *args[2] = {NULL, NULL};
	int nargs = 0, write = 0, qopts = 0;
	unsigned rounds = 1;
	long fail_at = -1;
	int compare = 0, invalid = 0;
	int err = 0;

	xnvme_opts_set_defaults(&opts);

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--sq-hostmem")) {
			qopts |= XNVME_QUEUE_SQ_HOSTMEM;
		} else if (!strcmp(argv[i], "--write")) {
			write = 1;
		} else if (!strcmp(argv[i], "--rounds") && (i + 1 < argc)) {
			rounds = (unsigned)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--fail-at") && (i + 1 < argc)) {
			fail_at = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--fail-with") && (i + 1 < argc)) {
			compare = !strcmp(argv[++i], "compare");
			invalid |= !compare && strcmp(argv[i], "range");
		} else if (nargs < 2) {
			args[nargs++] = argv[i];
		}
	}
	if (!nargs || !strcmp(args[0], "--help") || !rounds || invalid) {
		printf("Usage: %s <pci-id> [<homi-id>] [--sq-hostmem] [--write] [--rounds <n>] "
		       "[--fail-at <k>] [--fail-with range|compare]\n\n"
		       "Read with commands a HIP kernel submits on a GPU-resident queue, as a "
		       "client of the homi server <homi-id> when given, with the Submission "
		       "Queue in host memory with --sq-hostmem, after writing a "
		       "pattern to the blocks with --write, submitting each batch <n> times "
		       "with --rounds, and with the command of thread <k> past the end of the "
		       "namespace with --fail-at, or a Compare with data that differs from the "
		       "block with --fail-with compare\n",
		       argv[0]);
		return !nargs || !rounds || invalid;
	}

	snprintf(opts.be, sizeof(opts.be), "%s", "upcie-hip");
	if (nargs > 1) {
		opts.homi_id = (uint32_t)strtoul(args[1], NULL, 0);
	}
	err = xnvme_dev_open_uri(args[0], &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		return 1;
	}

	/*
	 * qdepth is both the HIP block dimension and the NVMe queue depth. Pass it as batch_size
	 * to the kernel to make all threads active. 63 commands and the extra entry the queue
	 * keeps fill exactly one 4 KiB page of submission queue in device memory.
	 */
	qdepth = 63;
	lba_nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	nsid = xnvme_dev_get_nsid(dev);
	if (fail_at >= (long)qdepth) {
		err = -EINVAL;
		xnvme_cli_perr("--fail-at is past the last thread", err);
		goto exit;
	}
	if (compare && (fail_at >= 0) &&
	    !xnvme_bits_get(xnvme_dev_get_ctrlr(dev)->oncs,
			    XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMCMPS)) {
		err = -ENOTSUP;
		xnvme_cli_perr("the controller does not support Compare", err);
		goto exit;
	}

	/* On upcie-hip, the buffer is in device memory */
	buf = (char *)xnvme_buf_alloc(dev, qdepth * lba_nbytes);
	if (!buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	if (write) {
		/* New for each run, so blocks an earlier run wrote do not match */
		uint32_t seed = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16);

		pattern = (char *)malloc(qdepth * lba_nbytes);
		if (!pattern) {
			err = -errno;
			xnvme_cli_perr("malloc(pattern)", err);
			goto exit;
		}
		for (size_t i = 0; i < qdepth * lba_nbytes; ++i) {
			pattern[i] = (char)((uint32_t)((i / 4) * 2654435761u + seed) >> 24);
		}
	}

	/* Prepare one command per thread with physical PRP addresses */
	h_cmds = (union xnvme_cmd_sqe *)calloc(qdepth, sizeof(*h_cmds));
	if (!h_cmds) {
		err = -errno;
		xnvme_cli_perr("calloc(h_cmds)", err);
		goto exit;
	}

	for (size_t i = 0; i < qdepth; i++) {
		err = xnvme_buf_vtophys(dev, buf + i * lba_nbytes, &phys);
		if (err) {
			xnvme_cli_perr("xnvme_buf_vtophys()", err);
			goto exit;
		}

		/* An LBA past the end of the namespace, which the controller fails */
		sqe_set_slba(&h_cmds[i],
			     (((long)i == fail_at) && !compare) ? xnvme_dev_get_ns(dev)->nsze : i);
		h_cmds[i].common.nsid = nsid;
		h_cmds[i].common.dptr.prp1_prp2.prp1 = phys;
		h_cmds[i].common.cdw12 = (uint32_t)xnvme_bits_set(
			h_cmds[i].common.cdw12, XNVME_SPEC_NVM_READ_CDW12_NLB,
			0); /* nlb is zero-based; 0 means 1 LBA */
	}

	/* Copy commands to device memory before passing to the kernel */
	herr = hipMalloc((void **)&d_cmds, qdepth * sizeof(*d_cmds));
	if (herr != hipSuccess) {
		fprintf(stderr, "hipMalloc(d_cmds): %s\n", hipGetErrorString(herr));
		err = -ENOMEM;
		goto exit;
	}

	/* Allocate a per-thread error buffer so the kernel can report failures */
	herr = hipMalloc((void **)&d_errors, qdepth * sizeof(int));
	if (herr != hipSuccess) {
		fprintf(stderr, "hipMalloc(d_errors): %s\n", hipGetErrorString(herr));
		err = -ENOMEM;
		goto exit;
	}

	err = xnvme_hip_queue_create(dev, qdepth, qopts, &gpu_queue);
	if (err) {
		xnvme_cli_perr("xnvme_hip_queue_create()", err);
		goto exit;
	}

	if (write) {
		if (hipMemcpy(buf, pattern, qdepth * lba_nbytes, hipMemcpyHostToDevice) !=
		    hipSuccess) {
			err = -EIO;
			xnvme_cli_perr("hipMemcpy(pattern)", err);
			goto exit;
		}
		err = run_kernel(gpu_queue, h_cmds, d_cmds, qdepth, XNVME_SPEC_NVM_WRITE_OPCODE,
				 rounds, fail_at, compare, d_errors);
		if (err) {
			goto exit;
		}
	}

	/* Unlike what the reads return, so a read that lands nowhere does not compare equal */
	if (hipMemset(buf, 0xA5, qdepth * lba_nbytes) != hipSuccess) {
		err = -EIO;
		xnvme_cli_perr("hipMemset(buf)", err);
		goto exit;
	}
	err = run_kernel(gpu_queue, h_cmds, d_cmds, qdepth, XNVME_SPEC_NVM_READ_OPCODE, rounds,
			 fail_at, compare, d_errors);
	if (err) {
		goto exit;
	}

	err = compare_with_sync_reads(dev, buf, write ? pattern : NULL, qdepth, lba_nbytes,
				      fail_at);
	if (!err) {
		printf("OK: %u round(s) of %zu GPU-submitted NVMe %s match synchronous reads%s\n",
		       rounds, qdepth, write ? "writes and reads" : "reads",
		       write ? " and the pattern written" : "");
	}

exit:
	if (gpu_queue) {
		xnvme_hip_queue_destroy(dev, gpu_queue);
	}
	(void)hipFree(d_errors);
	(void)hipFree(d_cmds);
	free(pattern);
	free(h_cmds);
	xnvme_buf_free(dev, buf);
	xnvme_dev_close(dev);

	return err ? 1 : 0;
}
// [host]
