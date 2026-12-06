// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * NVMe queues driven from CUDA kernels, on the queues of libxnvme
 *
 * Two arrangements, both on the upcie backend for a controller this process opened:
 *
 * GPU-initiated: xnvme_cuda_queue_create() places a queue pair in VRAM with
 * xnvme_queue_create() and 'external', maps the controller's doorbells for the GPU, and gives a
 * ::xnvme_aisio_queue in device memory. A kernel submits, rings the doorbells and reaps with the
 * functions of xnvme_aisio/xnvme_aisio.h, for example xnvme_aisio_io_group().
 *
 * GPU-assisted: xnvme_cuda_mirror_create() fills the 'cq' and 'cq_mirror' of a
 * ::xnvme_queue_opts for xnvme_queue_create(), with the completion queue in VRAM and a copy in
 * host memory that a resident kernel keeps. The CPU submits and reaps as on any queue, while the
 * controller writes its completions to VRAM beside the payloads.
 *
 * Both use the CUDA context current on the calling thread, the primary context of the device
 * that cudaSetDevice() selected unless the caller made another current. A queue holds at most
 * 512 commands, a power of 2, since each of its queues lies within one 64 KiB page of GPU memory.
 *
 * @note This API is experimental and may change without notice.
 *
 * @file xnvme_cuda.h
 */
#ifndef __XNVME_CUDA_H
#define __XNVME_CUDA_H

#include <stdint.h>
#include <libxnvme.h>
#include <xnvme_aisio/xnvme_aisio.h>

/**
 * Completion queue memory of a GPU-assisted queue, see xnvme_cuda_mirror_create()
 *
 * @struct xnvme_cuda_mirror
 */
struct xnvme_cuda_mirror;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create a queue pair in VRAM, driven from a CUDA kernel
 *
 * The doorbells are reached through the controller's BAR0 in sysfs, which takes CAP_SYS_ADMIN,
 * and, where the GPU's IOMMU domain translates, through a mapping of BAR0 into that domain with
 * the iommu_map_pa module.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri(), on the upcie backend
 * @param capacity Commands outstanding at most, a power of 2 within [1,512]
 * @param[out] queue A device pointer to the queue, for a kernel argument
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-EINVAL` for a
 * capacity out of range, `-ENOTSUP` when the controller is served by another process or is not
 * on upcie, or when xnvme_aisio_queue_check() decides from the queue's description that the GPU
 * does not reach it, `-EPERM` when BAR0 cannot be mapped, `-EPROTO` when the doorbells of the
 * queue lie past the page of doorbells the GPU reaches, and otherwise what xnvme_queue_create()
 * returns for an external queue.
 */
int
xnvme_cuda_queue_create(struct xnvme_dev *dev, uint32_t capacity,
			struct xnvme_aisio_queue **queue);

/**
 * Delete a queue pair from xnvme_cuda_queue_create(), once no kernel uses it
 *
 * @param dev The device handle the queue was created with
 * @param queue The queue to delete
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 */
int
xnvme_cuda_queue_delete(struct xnvme_dev *dev, struct xnvme_aisio_queue *queue);

/**
 * Allocate the completion queue of a GPU-assisted queue, and its copy that a kernel keeps
 *
 * Sets 'cq' in 'opts' to a completion queue in VRAM, registered with 'dev', and 'cq_mirror' to
 * host memory that a resident kernel keeps a copy of 'cq' in. Pass 'opts' to xnvme_queue_create()
 * next, with the same capacity, and delete the queue before the mirror.
 *
 * The kernel runs on a stream of its own for as long as a mirror exists, so the device is never
 * idle: a call that synchronises the device, such as cudaDeviceSynchronize() or cudaFree() of
 * device memory, waits until the last mirror is deleted.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri(), on the upcie backend
 * @param opts The options of the queue to create, with 'capacity' a power of 2 within [1,512]
 * @param[out] mirror The memory, for xnvme_cuda_mirror_delete()
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-ENOSPC` when 64
 * mirrors or queues exist.
 */
int
xnvme_cuda_mirror_create(struct xnvme_dev *dev, struct xnvme_queue_opts *opts,
			 struct xnvme_cuda_mirror **mirror);

/**
 * Delete what xnvme_cuda_mirror_create() allocated, after the queue was deleted
 *
 * @param dev The device handle the mirror was created with
 * @param mirror The mirror to delete
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 */
int
xnvme_cuda_mirror_delete(struct xnvme_dev *dev, struct xnvme_cuda_mirror *mirror);

#ifdef __cplusplus
}
#endif

#endif /* __XNVME_CUDA_H */
