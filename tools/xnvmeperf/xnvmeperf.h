// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __XNVMEPERF_H
#define __XNVMEPERF_H

#include <stddef.h>
#include <stdint.h>
#include <errno.h>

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
	uint32_t nbatches; ///< Groups a GPU-issued queue's depth takes turns in
	double report_freq;
	enum iopattern pattern;
	int queue_opts;
	enum xnvmeperf_completion completion;
	int buf_host_bounce;
	uint8_t gpu_buf; ///< Allocate IO buffers on the GPU; set by --be 'io_uring_dmabuf'
	struct xnvme_mem_info dmabuf; ///< The payloads' dma-buf, see xnvmeperf_dmabuf_describe()
	void *dmabuf_va; ///< Addresses reserved for the dma-buf, never accessed; NULL for none
	size_t dmabuf_nbytes;
	struct xnvme_opts opts;
};

extern struct xnvme_cli g_xnvmeperf_storage_cli;

int
fill_pattern(void *buf, size_t nbytes, uint64_t slba, uint16_t nlb);

void
print_intermediate_header(void);

void
print_intermediate_result(double elapsed, double interval, uint64_t completed, uint32_t iosize);

#ifdef XNVME_BE_UPCIE_CUDA_ENABLED
int
xnvmeperf_cuda_run_io(struct xnvme_dev **devs, const struct xnvmeperf_args *args,
		      uint64_t *completed_per_dev, uint64_t *failed_per_dev, float *elapsed_ms);
int
xnvmeperf_cuda_verify_io(struct xnvme_dev **devs, const struct xnvmeperf_args *args);
int
xnvmeperf_cuda_ctx_create(uint32_t gpu_id, void **ctx);
int
xnvmeperf_cuda_ctx_check(void *ctx);
void
xnvmeperf_cuda_ctx_destroy(void *ctx);
#else
static inline int
xnvmeperf_cuda_run_io(struct xnvme_dev **XNVME_UNUSED(devs),
		      const struct xnvmeperf_args *XNVME_UNUSED(args),
		      uint64_t *XNVME_UNUSED(completed_per_dev),
		      uint64_t *XNVME_UNUSED(failed_per_dev), float *XNVME_UNUSED(elapsed_ms))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_cuda_verify_io(struct xnvme_dev **XNVME_UNUSED(devs),
			 const struct xnvmeperf_args *XNVME_UNUSED(args))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_cuda_ctx_create(uint32_t XNVME_UNUSED(gpu_id), void **XNVME_UNUSED(ctx))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_cuda_ctx_check(void *XNVME_UNUSED(ctx))
{
	return -ENOSYS;
}

static inline void
xnvmeperf_cuda_ctx_destroy(void *XNVME_UNUSED(ctx))
{
}
#endif

/* Built by hipcc when upcie-hip is enabled; see meson.build */
#ifdef XNVMEPERF_HIP_RUN
int
xnvmeperf_hip_run_io(struct xnvme_dev **devs, const struct xnvmeperf_args *args,
		     uint64_t *completed_per_dev, uint64_t *failed_per_dev, float *elapsed_ms);
int
xnvmeperf_hip_verify_io(struct xnvme_dev **devs, const struct xnvmeperf_args *args);
int
xnvmeperf_hip_ctx_create(uint32_t gpu_id, void **ctx);
int
xnvmeperf_hip_ctx_check(void *ctx);
void
xnvmeperf_hip_ctx_destroy(void *ctx);
#else
static inline int
xnvmeperf_hip_run_io(struct xnvme_dev **XNVME_UNUSED(devs),
		     const struct xnvmeperf_args *XNVME_UNUSED(args),
		     uint64_t *XNVME_UNUSED(completed_per_dev),
		     uint64_t *XNVME_UNUSED(failed_per_dev), float *XNVME_UNUSED(elapsed_ms))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_hip_verify_io(struct xnvme_dev **XNVME_UNUSED(devs),
			const struct xnvmeperf_args *XNVME_UNUSED(args))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_hip_ctx_create(uint32_t XNVME_UNUSED(gpu_id), void **XNVME_UNUSED(ctx))
{
	return -ENOSYS;
}

static inline int
xnvmeperf_hip_ctx_check(void *XNVME_UNUSED(ctx))
{
	return -ENOSYS;
}

static inline void
xnvmeperf_hip_ctx_destroy(void *XNVME_UNUSED(ctx))
{
}
#endif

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
