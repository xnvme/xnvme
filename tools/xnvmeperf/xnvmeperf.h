// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __XNVMEPERF_H
#define __XNVMEPERF_H

#include <stddef.h>
#include <stdint.h>

#include <libxnvme.h>

enum iopattern {
	IOPATTERN_READ      = 1,
	IOPATTERN_WRITE     = 2,
	IOPATTERN_RANDREAD  = 3,
	IOPATTERN_RANDWRITE = 4,
	IOPATTERN_VERIFY    = 5, ///< Used for verify subcommand
};

/**
 * How a job's completed IOs are delivered; selected with --completion
 */
enum xnvmeperf_completion {
	XNVMEPERF_COMPLETION_CB   = 0, ///< The callback of the queue, from xnvme_queue_poke()
	XNVMEPERF_COMPLETION_REAP = 1, ///< Retrieved with xnvme_queue_reap()
};

struct xnvmeperf_args {
	int ndevs;
	const char **dev_uris;
	uint16_t ncpus;
	uint16_t *cpus;
	uint32_t qdepth;
	uint32_t iosize;
	uint32_t time;
	uint32_t count;
	uint32_t nqueues;
	double report_freq;
	enum iopattern pattern;
	int queue_opts;
	enum xnvmeperf_completion completion;
	int buf_host_bounce;
	uint8_t gpu_buf; ///< Allocate IO buffers on the GPU; set by --be 'io_uring_dmabuf'
	uint32_t gpu_id; ///< --gpu-id: the GPU of gpu_buf and of --buf-host-bounce
	int dmabuf_fd;   ///< --dmabuf-fd: the payloads in this inherited dma-buf; -1 for none
	void *dmabuf_va; ///< Addresses reserved for the dma-buf, never accessed; NULL for none
	size_t dmabuf_nbytes;
	struct xnvme_opts opts;
};

extern struct xnvme_cli g_xnvmeperf_storage_cli;

#endif /* __XNVMEPERF_H */
