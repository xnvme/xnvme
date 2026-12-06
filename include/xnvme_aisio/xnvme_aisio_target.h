/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * What xnvme_aisio.h needs from the compiler it is compiled with
 *
 * One set of macros per target: C and C++ on the CPU, CUDA, HIP and OpenCL C. Define a macro
 * before including xnvme_aisio.h to replace the target's definition of it.
 *
 * - XNVME_AISIO_FUNC: the qualifiers of a function code on the accelerator calls
 * - XNVME_AISIO_GLOBAL: the address space of memory the queues and doorbells lie in
 * - XNVME_AISIO_FENCE(): orders the memory accesses before it before those after it, as the
 *   controller and other devices observe them. On OpenCL C it is mem_fence(CLK_GLOBAL_MEM_FENCE),
 *   which the specification does not say orders a store to a queue before the store to a
 *   doorbell across PCIe; that it does is unverified, so an implementation where it does not
 *   defines XNVME_AISIO_FENCE()
 * - XNVME_AISIO_NOW_NS(): a clock in nanoseconds; a target without one, OpenCL C, counts a poll
 *   as a nanosecond, see xnvme_aisio_cq_find()
 * - XNVME_AISIO_BARRIER(): waits until every thread of the group calling
 *   xnvme_aisio_io_group() has reached it, with its memory accesses before the barrier visible
 *   to the group; C and C++ have none, so the caller defines it to use xnvme_aisio_io_group()
 *
 * @file xnvme_aisio_target.h
 */
#ifndef __XNVME_AISIO_TARGET_H
#define __XNVME_AISIO_TARGET_H

#include "../libxnvme_queue_info.h"

#if defined(__OPENCL_C_VERSION__)
#ifndef XNVME_AISIO_FUNC
#define XNVME_AISIO_FUNC static inline
#endif
#ifndef XNVME_AISIO_GLOBAL
#define XNVME_AISIO_GLOBAL __global
#endif
#ifndef XNVME_AISIO_FENCE
#define XNVME_AISIO_FENCE() mem_fence(CLK_GLOBAL_MEM_FENCE)
#endif
#ifndef XNVME_AISIO_BARRIER
#define XNVME_AISIO_BARRIER() barrier(CLK_GLOBAL_MEM_FENCE | CLK_LOCAL_MEM_FENCE)
#endif

#elif defined(__CUDACC__) || defined(__HIP__) || defined(__HIPCC__)
#ifndef XNVME_AISIO_FUNC
#define XNVME_AISIO_FUNC static inline __device__
#endif
#ifndef XNVME_AISIO_GLOBAL
#define XNVME_AISIO_GLOBAL
#endif
#ifndef XNVME_AISIO_FENCE
#define XNVME_AISIO_FENCE() __threadfence_system()
#endif
#ifndef XNVME_AISIO_BARRIER
#define XNVME_AISIO_BARRIER() __syncthreads()
#endif
#ifndef XNVME_AISIO_NOW_NS
#if defined(__CUDACC__)
static inline __device__ uint64_t
xnvme_aisio_cuda_ns(void)
{
	uint64_t ns;

	asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(ns));

	return ns;
}
#define XNVME_AISIO_NOW_NS() xnvme_aisio_cuda_ns()
#else
#ifndef XNVME_AISIO_HIP_WALL_CLOCK_MHZ
/// The rate of wall_clock64(); hipDeviceAttributeWallClockRate gives it in kHz
#define XNVME_AISIO_HIP_WALL_CLOCK_MHZ 100
#endif
#define XNVME_AISIO_NOW_NS() ((uint64_t)wall_clock64() * 1000 / XNVME_AISIO_HIP_WALL_CLOCK_MHZ)
#endif
#endif

#else
#ifndef XNVME_AISIO_FUNC
#define XNVME_AISIO_FUNC static inline
#endif
#ifndef XNVME_AISIO_GLOBAL
#define XNVME_AISIO_GLOBAL
#endif
#ifndef XNVME_AISIO_FENCE
#define XNVME_AISIO_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
#ifndef XNVME_AISIO_NOW_NS
#include <time.h>
#if defined(CLOCK_MONOTONIC)
static inline uint64_t
xnvme_aisio_cpu_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#define XNVME_AISIO_NOW_NS() xnvme_aisio_cpu_ns()
#endif
#endif
#endif

#endif /* __XNVME_AISIO_TARGET_H */
