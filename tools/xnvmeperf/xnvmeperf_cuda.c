// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause
#include <cuda_runtime_api.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libxnvme.h>
#include "xnvmeperf_gpu.h"

struct xnvmeperf_gpu {
	uint32_t iosize;
	uint32_t nslots;
	uint8_t *dev;
	cudaStream_t stream;
	cudaEvent_t *events;
	void **hbufs;
	uint8_t *pending;
};

int
xnvmeperf_gpu_set_device(uint32_t gpu_id)
{
	cudaError_t cerr = cudaSetDevice((int)gpu_id);

	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaSetDevice(%u): %s\n", gpu_id,
			cudaGetErrorString(cerr));
		return -EIO;
	}
	return 0;
}

struct xnvmeperf_gpu *
xnvmeperf_gpu_bounce_open(uint32_t gpu_id, uint32_t iosize, uint32_t nslots)
{
	struct xnvmeperf_gpu *gpu;
	cudaError_t cerr;

	if (xnvmeperf_gpu_set_device(gpu_id)) {
		return NULL;
	}
	gpu = (struct xnvmeperf_gpu *)calloc(1, sizeof(*gpu));
	if (!gpu) {
		errno = ENOMEM;
		return NULL;
	}
	gpu->iosize = iosize;
	gpu->nslots = nslots;
	gpu->events = (cudaEvent_t *)calloc(nslots, sizeof(*gpu->events));
	gpu->hbufs = (void **)calloc(nslots, sizeof(*gpu->hbufs));
	gpu->pending = (uint8_t *)calloc(nslots, sizeof(*gpu->pending));
	if (!gpu->events || !gpu->hbufs || !gpu->pending) {
		goto failed;
	}

	cerr = cudaMalloc((void **)&gpu->dev, (size_t)nslots * iosize);
	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaMalloc(%zu): %s\n", (size_t)nslots * iosize,
			cudaGetErrorString(cerr));
		goto failed;
	}
	cerr = cudaStreamCreateWithFlags(&gpu->stream, cudaStreamNonBlocking);
	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaStreamCreate(): %s\n", cudaGetErrorString(cerr));
		goto failed;
	}
	for (uint32_t i = 0; i < nslots; i++) {
		cerr = cudaEventCreateWithFlags(&gpu->events[i], cudaEventDisableTiming);
		if (cerr != cudaSuccess) {
			fprintf(stderr, "Failed: cudaEventCreate(): %s\n",
				cudaGetErrorString(cerr));
			goto failed;
		}
	}
	return gpu;

failed:
	xnvmeperf_gpu_bounce_close(gpu);
	errno = ENOMEM;
	return NULL;
}

int
xnvmeperf_gpu_bounce_register(struct xnvmeperf_gpu *gpu, uint32_t slot, void *hbuf)
{
	cudaError_t cerr;

	gpu->hbufs[slot] = hbuf;
	cerr = cudaHostRegister(hbuf, gpu->iosize, cudaHostRegisterDefault);
	if (cerr == cudaErrorHostMemoryAlreadyRegistered) {
		cudaGetLastError();
		return 0;
	}
	if (cerr != cudaSuccess) {
		/* Unregistered, the copy runs at the pageable rate, which the report shows */
		gpu->hbufs[slot] = NULL;
		fprintf(stderr, "Warning: cudaHostRegister(%p): %s; copy will be pageable\n", hbuf,
			cudaGetErrorString(cerr));
		cudaGetLastError();
		return -EIO;
	}
	return 0;
}

int
xnvmeperf_gpu_bounce_ready(struct xnvmeperf_gpu *gpu, uint32_t slot)
{
	if (!gpu->pending[slot]) {
		return 1;
	}
	if (cudaEventQuery(gpu->events[slot]) == cudaSuccess) {
		gpu->pending[slot] = 0;
		return 1;
	}
	return 0;
}

int
xnvmeperf_gpu_bounce_copy(struct xnvmeperf_gpu *gpu, uint32_t slot, void *hbuf)
{
	cudaError_t cerr;

	cerr = cudaMemcpyAsync(gpu->dev + (size_t)slot * gpu->iosize, hbuf, gpu->iosize,
			       cudaMemcpyHostToDevice, gpu->stream);
	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaMemcpyAsync(): %s\n", cudaGetErrorString(cerr));
		return -EIO;
	}
	cudaEventRecord(gpu->events[slot], gpu->stream);
	gpu->pending[slot] = 1;
	return 0;
}

void
xnvmeperf_gpu_bounce_drain(struct xnvmeperf_gpu *gpu)
{
	cudaStreamSynchronize(gpu->stream);
	memset(gpu->pending, 0, gpu->nslots);
}

void
xnvmeperf_gpu_bounce_close(struct xnvmeperf_gpu *gpu)
{
	if (!gpu) {
		return;
	}
	if (gpu->stream) {
		cudaStreamSynchronize(gpu->stream);
	}
	for (uint32_t i = 0; i < gpu->nslots; i++) {
		if (gpu->hbufs && gpu->hbufs[i]) {
			cudaHostUnregister(gpu->hbufs[i]);
		}
		if (gpu->events && gpu->events[i]) {
			cudaEventDestroy(gpu->events[i]);
		}
	}
	if (gpu->dev) {
		cudaFree(gpu->dev);
	}
	if (gpu->stream) {
		cudaStreamDestroy(gpu->stream);
	}
	cudaGetLastError();
	free(gpu->events);
	free(gpu->hbufs);
	free(gpu->pending);
	free(gpu);
}

static double
_now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int
xnvmeperf_htod_roofline(uint32_t gpu_id, uint32_t iosize, uint32_t nslots, uint32_t seconds,
			double *gbps)
{
	uint8_t *hbuf = NULL, *dev = NULL;
	cudaStream_t stream = NULL;
	cudaEvent_t *events = NULL;
	uint8_t *pending = NULL;
	uint64_t done = 0;
	double t0, elapsed;
	cudaError_t cerr;
	int err = 0;

	if (xnvmeperf_gpu_set_device(gpu_id)) {
		return -EIO;
	}
	events = (cudaEvent_t *)calloc(nslots, sizeof(*events));
	pending = (uint8_t *)calloc(nslots, sizeof(*pending));
	if (!events || !pending) {
		err = -ENOMEM;
		goto out;
	}
	if ((cerr = cudaHostAlloc((void **)&hbuf, iosize, cudaHostAllocDefault)) != cudaSuccess ||
	    (cerr = cudaMalloc((void **)&dev, (size_t)nslots * iosize)) != cudaSuccess ||
	    (cerr = cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking)) != cudaSuccess) {
		fprintf(stderr, "Failed: roofline setup: %s\n", cudaGetErrorString(cerr));
		err = -EIO;
		goto out;
	}
	for (uint32_t i = 0; i < nslots; i++) {
		if ((cerr = cudaEventCreateWithFlags(&events[i], cudaEventDisableTiming)) !=
		    cudaSuccess) {
			fprintf(stderr, "Failed: cudaEventCreate(): %s\n",
				cudaGetErrorString(cerr));
			err = -EIO;
			goto out;
		}
	}

	t0 = _now_s();
	while (_now_s() - t0 < (double)seconds) {
		for (uint32_t s = 0; s < nslots; s++) {
			if (pending[s] && cudaEventQuery(events[s]) != cudaSuccess) {
				continue;
			}
			cudaMemcpyAsync(dev + (size_t)s * iosize, hbuf, iosize,
					cudaMemcpyHostToDevice, stream);
			cudaEventRecord(events[s], stream);
			pending[s] = 1;
			done++;
		}
	}
	cudaStreamSynchronize(stream);
	elapsed = _now_s() - t0;
	*gbps = (double)done * (double)iosize / elapsed / 1e9;

out:
	if (events) {
		for (uint32_t i = 0; i < nslots; i++) {
			if (events[i]) {
				cudaEventDestroy(events[i]);
			}
		}
	}
	if (stream) {
		cudaStreamDestroy(stream);
	}
	if (dev) {
		cudaFree(dev);
	}
	if (hbuf) {
		cudaFreeHost(hbuf);
	}
	cudaGetLastError();
	free(events);
	free(pending);
	return err;
}

void *
xnvmeperf_gpu_buf_alloc(uint32_t gpu_id, size_t nbytes)
{
	void *buf = NULL;
	cudaError_t cerr;

	cerr = cudaSetDevice((int)gpu_id);
	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaSetDevice(%u): %s\n", gpu_id,
			cudaGetErrorString(cerr));
		errno = ENODEV;
		return NULL;
	}

	cerr = cudaMalloc(&buf, nbytes);
	if (cerr != cudaSuccess) {
		fprintf(stderr, "Failed: cudaMalloc(%zu): %s\n", nbytes, cudaGetErrorString(cerr));
		errno = ENOMEM;
		return NULL;
	}

	return buf;
}

void
xnvmeperf_gpu_buf_free(void *buf)
{
	cudaFree(buf);
}
