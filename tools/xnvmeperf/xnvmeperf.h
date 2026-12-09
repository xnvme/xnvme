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
	struct xnvme_mem_info dmabuf; ///< The payloads' dma-buf, see xnvmeperf_dmabuf_describe()
	void *dmabuf_va; ///< Addresses reserved for the dma-buf, never accessed; NULL for none
	size_t dmabuf_nbytes;
	struct xnvme_opts opts;
};

extern struct xnvme_cli g_xnvmeperf_storage_cli;

/**
 * Describe the dma-buf of --dmabuf-fd in 'mem' as --dmabuf-kind and --dmabuf-owner say
 *
 * The dma-buf comes from the parent process, which knows what it holds; xnvmeperf does not
 * guess it. --dmabuf-kind is required with --dmabuf-fd; --dmabuf-owner is required for 'device'
 * and not taken for 'host'. Sets 'kind', 'owner' and 'dmabuf_fd' of 'mem'; 'dmabuf_fd' is -1
 * when --dmabuf-fd is not given.
 *
 * @return 0 on success, -EINVAL, with the error printed, for options that do not describe a
 * dma-buf
 */
int
xnvmeperf_dmabuf_describe(const struct xnvme_cli *cli, struct xnvme_mem_info *mem);

/**
 * Register the whole dma-buf that 'desc' describes at 'vaddr' with xnvme_buf_register_dmabuf()
 */
int
xnvmeperf_register_dmabuf(struct xnvme_dev *dev, const struct xnvme_mem_info *desc, void *vaddr);

#endif /* __XNVMEPERF_H */
