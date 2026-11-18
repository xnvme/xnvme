// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <dirent.h>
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
 * GPU-resident NVMe IO example for HIP
 *
 * Demonstrates how to use the libxnvme_hip API to submit NVMe commands from a HIP kernel using a
 * GPU-resident queue pair, and compares what the kernel read with what synchronous reads from the
 * CPU return. With --write, the kernel first writes a pattern, which the reads must return. With
 * --rounds, each kernel submits its batch that many times, which wraps the queues. The GPU writes
 * the doorbells itself where HIP registers them for it, else a host thread writes them, which the
 * example asks for with XNVME_QUEUE_DOORBELL_RELAY. With --relay, the example asks for the host
 * thread from the start, for a GPU whose stores to a registered BAR do not reach the controller.
 * With --fail-at <k>, the command of thread k lies past the end of the namespace, and the example
 * checks that thread k, and no other, gets the error, which the controller may post out of order.
 *
 * Usage: xnvme-example-hip <pci-id> [homi-id] [--sq-hostmem] [--relay] [--write] [--rounds <n>]
 *                          [--fail-at <k>]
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

/* Submits 'opcode' for every command of the batch, 'rounds' times, from one HIP kernel */
static int
run_kernel(struct xnvme_hip_queue *gpu_queue, union xnvme_cmd_sqe *h_cmds,
	   union xnvme_cmd_sqe *d_cmds, size_t qdepth, uint8_t opcode, unsigned rounds,
	   long fail_at, int *d_errors)
{
	int h_errors[64] = {0};
	hipError_t herr;
	int err = 0;

	for (size_t i = 0; i < qdepth; i++) {
		h_cmds[i].common.cdw0 =
			xnvme_bits_set(h_cmds[i].common.cdw0,
				       XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC, opcode);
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
		int expected = ((long)i == fail_at) ? XNVME_SPEC_NVM_GENERIC_COMMAND_STATUS_LBA_OUT_OF_RANGE : 0;

		if (h_errors[i] != expected) {
			fprintf(stderr, "thread %zu: status %d, expected %d\n", i, h_errors[i],
				expected);
			err = -EIO;
		}
	}

	return err;
}

// [host]
/**
 * Whether the doorbell relay of xnvme_hip_queue_create() runs: 1 or 0, -1 when /proc is not
 * readable
 *
 * The example reports the relay from the thread the library names, rather than from the option
 * it passed, so that the report shows what the library did.
 */
static int
relay_running(void)
{
	char path[288], name[32];
	DIR *dir = opendir("/proc/self/task");
	struct dirent *ent;
	int found = 0;

	if (!dir) {
		return -1;
	}
	while (!found && (ent = readdir(dir))) {
		FILE *comm;

		if (ent->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "/proc/self/task/%s/comm", ent->d_name);
		comm = fopen(path, "r");
		if (!comm) {
			continue;
		}
		found = fgets(name, sizeof(name), comm) && !strcmp(name, "xnvme-hip-relay\n");
		fclose(comm);
	}
	closedir(dir);

	return found;
}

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
	int nargs = 0, qopts = 0, relay = 0, write = 0, relayed;
	unsigned rounds = 1;
	long fail_at = -1;
	uint64_t slba;
	int err = 0;

	xnvme_opts_set_defaults(&opts);

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--sq-hostmem")) {
			qopts |= XNVME_QUEUE_SQ_HOSTMEM;
		} else if (!strcmp(argv[i], "--relay")) {
			relay = 1;
		} else if (!strcmp(argv[i], "--write")) {
			write = 1;
		} else if (!strcmp(argv[i], "--rounds") && (i + 1 < argc)) {
			rounds = (unsigned)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--fail-at") && (i + 1 < argc)) {
			fail_at = strtol(argv[++i], NULL, 0);
		} else if (nargs < 2) {
			args[nargs++] = argv[i];
		}
	}
	if (!nargs || !strcmp(args[0], "--help") || !rounds) {
		printf("Usage: %s <pci-id> [<homi-id>] [--sq-hostmem] [--relay] [--write] "
		       "[--rounds <n>] [--fail-at <k>]\n\n"
		       "Read with commands a HIP kernel submits on a GPU-resident queue, as a "
		       "client of the homi server <homi-id> when given, with the submission queue "
		       "in host memory with --sq-hostmem, with the doorbells written by a host "
		       "thread with --relay, after writing a pattern to the blocks with --write, "
		       "submitting each batch <n> times with --rounds, and with the command of "
		       "thread <k> past the end of the namespace with --fail-at\n",
		       argv[0]);
		return !nargs || !rounds;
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
		slba = ((long)i == fail_at) ? xnvme_dev_get_ns(dev)->nsze : i;
		h_cmds[i].common.cdw10 = (uint32_t)slba;
		h_cmds[i].common.cdw11 = (uint32_t)(slba >> 32);
		h_cmds[i].common.nsid = nsid;
		h_cmds[i].common.dptr.prp1_prp2.prp1 = phys;
		/* nlb is zero-based; 0 means 1 LBA */
		h_cmds[i].common.cdw12 =
			xnvme_bits_set(h_cmds[i].common.cdw12, XNVME_SPEC_NVM_READ_CDW12_NLB, 0);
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

	err = relay ? -ENOTSUP : xnvme_hip_queue_create(dev, qdepth, qopts, &gpu_queue);
	if (err == -ENOTSUP) {
		err = xnvme_hip_queue_create(dev, qdepth, qopts | XNVME_QUEUE_DOORBELL_RELAY,
					     &gpu_queue);
	}
	if (err) {
		xnvme_cli_perr("xnvme_hip_queue_create()", err);
		goto exit;
	}
	relayed = relay_running();
	printf("doorbells: %s\n", relayed < 0 ? "unknown, /proc is not readable"
				  : relayed   ? "relayed by a host thread"
					      : "written by the GPU");

	if (write) {
		if (hipMemcpy(buf, pattern, qdepth * lba_nbytes, hipMemcpyHostToDevice) !=
		    hipSuccess) {
			err = -EIO;
			xnvme_cli_perr("hipMemcpy(pattern)", err);
			goto exit;
		}
		err = run_kernel(gpu_queue, h_cmds, d_cmds, qdepth, XNVME_SPEC_NVM_WRITE_OPCODE,
				 rounds, fail_at, d_errors);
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
			 fail_at, d_errors);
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
