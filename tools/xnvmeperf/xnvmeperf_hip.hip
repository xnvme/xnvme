// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <hip/hip_runtime.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include <libxnvme.h>

extern "C" {
#include "xnvmeperf.h"
}

/**
 * GPU-initiated NVMe benchmark, HIP/ROCm; counterpart of `xnvmeperf_cuda.cu`
 *
 * IO buffers are VRAM on upcie-hip, so they are only touched via hipMemcpy and xnvme_buf_*.
 */

/**
 * One HIP block per queue; each thread owns one queue slot and advances
 * sequentially by qdepth * nlbas per round, wrapping at the device boundary.
 */
__global__ static void
xnvmeperf_hip_kernel_seq(struct xnvme_hip_queue **qps, union xnvme_spec_sqe *cmds,
			 uint64_t *nblocks, uint16_t nlbas, volatile int *stop,
			 uint64_t *out_rounds, uint64_t *out_failed)
{
	union xnvme_spec_sqe cmd;
	uint64_t cap, offset, rounds = 0, failed = 0;
	__shared__ int s_stop;
	int err;

	const size_t bid = blockIdx.x;
	const size_t tid = threadIdx.x;
	const size_t qdepth = blockDim.x;

	cap = nblocks[bid];
	cmd = cmds[bid * qdepth + tid];
	offset = (uint64_t)tid * nlbas;

	while (true) {
		/* One thread samples the stop flag for the whole block; wavefronts that
		 * disagreed would deadlock on the barriers in xnvme_hip_cmd_io(). */
		if (tid == 0) {
			s_stop = *stop;
		}

		__syncthreads();
		if (s_stop) {
			break;
		}

		cmd.nvm.slba = offset;

		offset += (uint64_t)qdepth * nlbas;
		if (offset >= cap * (uint64_t)nlbas) {
			offset = (uint64_t)tid * nlbas;
		}

		err = xnvme_hip_cmd_io(qps[bid], &cmd, tid, qdepth);

		/* Only thread 0's count is stored, so only it needs to count. */
		if (tid == 0) {
			rounds++;
		}
		if (err) {
			failed++;
		}
	}

	if (tid == 0) {
		out_rounds[bid] = rounds;
	}
	atomicAdd((unsigned long long *)&out_failed[bid], (unsigned long long)failed);
}

/**
 * One HIP block per queue; each thread owns one queue slot and picks a random
 * LBA each round using an independent per-thread LCG seeded from seeds.
 */
__global__ static void
xnvmeperf_hip_kernel_rand(struct xnvme_hip_queue **qps, union xnvme_spec_sqe *cmds,
			  uint64_t *nblocks, uint16_t nlbas, uint64_t *seeds, volatile int *stop,
			  uint64_t *out_rounds, uint64_t *out_failed)
{
	union xnvme_spec_sqe cmd;
	uint64_t cap, slba, seed, rounds = 0, failed = 0;
	__shared__ int s_stop;
	int err;

	const size_t bid = blockIdx.x;
	const size_t tid = threadIdx.x;
	const size_t qdepth = blockDim.x;

	cap = nblocks[bid];
	cmd = cmds[bid * qdepth + tid];
	seed = seeds[bid * qdepth + tid];

	while (true) {
		if (tid == 0) {
			s_stop = *stop;
		}

		__syncthreads();
		if (s_stop) {
			break;
		}

		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		slba = ((seed >> 33) % cap) * (uint64_t)nlbas;

		cmd.nvm.slba = slba;

		err = xnvme_hip_cmd_io(qps[bid], &cmd, tid, qdepth);

		/* Only thread 0's count is stored, so only it needs to count. */
		if (tid == 0) {
			rounds++;
		}
		if (err) {
			failed++;
		}
	}

	if (tid == 0) {
		out_rounds[bid] = rounds;
	}
	atomicAdd((unsigned long long *)&out_failed[bid], (unsigned long long)failed);
}

static hipError_t
hip_sync_check(void)
{
	hipError_t herr = hipGetLastError();
	if (herr) {
		fprintf(stderr, "Failed: hipGetLastError(): %s\n", hipGetErrorString(herr));
		return herr;
	}
	herr = hipDeviceSynchronize();
	if (herr) {
		fprintf(stderr, "Failed: hipDeviceSynchronize(): %s\n", hipGetErrorString(herr));
	}
	return herr;
}

static hipError_t
hip_upload(void **d_ptr, const void *h_ptr, size_t nbytes)
{
	hipError_t herr;

	herr = hipMalloc(d_ptr, nbytes);
	if (herr) {
		fprintf(stderr, "Failed: hipMalloc(): %s\n", hipGetErrorString(herr));
		return herr;
	}

	herr = hipMemcpy(*d_ptr, h_ptr, nbytes, hipMemcpyHostToDevice);
	if (herr) {
		fprintf(stderr, "Failed: hipMemcpy(): %s\n", hipGetErrorString(herr));
	}
	return herr;
}

/**
 * Allocates qdepth DMA buffers for one queue; for iosize spanning more than two
 * pages an additional PRP-list page is allocated per slot.
 */
static int
xnvmeperf_hip_alloc_bufs(struct xnvme_dev *dev, uint32_t iosize, uint32_t qdepth, void ***out_bufs,
			 void ***out_prp_bufs)
{
	void **bufs, **prp_bufs = NULL;
	uint64_t npages;
	uint32_t pagesize;
	int err = 0;

	pagesize = (uint32_t)getpagesize();
	npages = ((uint64_t)iosize + pagesize - 1) / pagesize;

	bufs = (void **)calloc(qdepth, sizeof(*bufs));
	if (!bufs) {
		xnvme_cli_perr("Failed: calloc()", -ENOMEM);
		return -ENOMEM;
	}

	if (npages > 2) {
		prp_bufs = (void **)calloc(qdepth, sizeof(*prp_bufs));
		if (!prp_bufs) {
			xnvme_cli_perr("Failed: calloc()", -ENOMEM);
			free(bufs);
			return -ENOMEM;
		}
	}

	for (uint32_t i = 0; i < qdepth; i++) {
		bufs[i] = xnvme_buf_alloc(dev, iosize);
		if (!bufs[i]) {
			err = -ENOMEM;
			xnvme_cli_perr("Failed: xnvme_buf_alloc()", err);
			goto err_free_allocs;
		}
		if (npages > 2) {
			prp_bufs[i] = xnvme_buf_alloc(dev, pagesize);
			if (!prp_bufs[i]) {
				err = -ENOMEM;
				xnvme_cli_perr("Failed: xnvme_buf_alloc()", err);
				goto err_free_allocs;
			}
		}
	}

	*out_bufs = bufs;
	*out_prp_bufs = prp_bufs;
	return 0;

err_free_allocs:
	for (uint32_t i = 0; i < qdepth; i++) {
		if (bufs[i]) {
			xnvme_buf_free(dev, bufs[i]);
		}
		if (prp_bufs && prp_bufs[i]) {
			xnvme_buf_free(dev, prp_bufs[i]);
		}
	}
	free(prp_bufs);
	free(bufs);
	return err;
}

/**
 * Resolves physical buffer addresses and sets PRP1/PRP2 (1-page and 2-page
 * cases) or builds a PRP list in prp_bufs and points PRP2 at it (>2 pages).
 */
static int
xnvmeperf_hip_fill_cmds(struct xnvme_dev *dev, uint32_t iosize, uint32_t qdepth, uint8_t opcode,
			uint32_t nsid, uint16_t nlb, void **bufs, void **prp_bufs,
			union xnvme_spec_sqe *h_cmds)
{
	uint64_t prp1, prp2, prp_list_phys, page_phys, npages, *prp_list = NULL;
	uint32_t pagesize;
	hipError_t herr;
	int err = 0;

	pagesize = (uint32_t)getpagesize();
	npages = ((uint64_t)iosize + pagesize - 1) / pagesize;

	if (npages > 2) {
		/* PRP-list buffer is one page; reject iosize whose list overflows it. */
		if ((npages - 1) * sizeof(uint64_t) > pagesize) {
			fprintf(stderr,
				"Error: iosize %u requires a PRP list larger than one page\n",
				iosize);
			return -EINVAL;
		}
		prp_list = (uint64_t *)malloc((npages - 1) * sizeof(*prp_list));
		if (!prp_list) {
			xnvme_cli_perr("Failed: malloc()", -ENOMEM);
			return -ENOMEM;
		}
	}

	for (uint32_t i = 0; i < qdepth; i++) {
		err = xnvme_buf_vtophys(dev, bufs[i], &prp1);
		if (err) {
			xnvme_cli_perr("Failed: xnvme_buf_vtophys()", err);
			goto done;
		}

		h_cmds[i].common.opcode = opcode;
		h_cmds[i].common.nsid = nsid;
		h_cmds[i].nvm.nlb = nlb;
		h_cmds[i].common.dptr.prp.prp1 = prp1;

		if (npages == 2) {
			err = xnvme_buf_vtophys(dev, (char *)bufs[i] + pagesize, &prp2);
			if (err) {
				xnvme_cli_perr("Failed: xnvme_buf_vtophys()", err);
				goto done;
			}
			h_cmds[i].common.dptr.prp.prp2 = prp2;
		} else if (npages > 2) {
			for (uint64_t p = 1; p < npages; p++) {
				err = xnvme_buf_vtophys(dev, (char *)bufs[i] + p * pagesize,
							&page_phys);
				if (err) {
					xnvme_cli_perr("Failed: xnvme_buf_vtophys()", err);
					goto done;
				}
				prp_list[p - 1] = page_phys;
			}

			err = xnvme_buf_vtophys(dev, prp_bufs[i], &prp_list_phys);
			if (err) {
				xnvme_cli_perr("Failed: xnvme_buf_vtophys()", err);
				goto done;
			}

			/* prp_bufs[i] is VRAM, so the list is uploaded, not memcpy'd. */
			herr = hipMemcpy(prp_bufs[i], prp_list, (npages - 1) * sizeof(*prp_list),
					 hipMemcpyHostToDevice);
			if (herr) {
				fprintf(stderr, "Failed: hipMemcpy(): %s\n",
					hipGetErrorString(herr));
				err = -EIO;
				goto done;
			}

			h_cmds[i].common.dptr.prp.prp2 = prp_list_phys;
		}
	}

done:
	free(prp_list);
	return err;
}

static int
xnvmeperf_hip_build_cmds(struct xnvme_dev **devs, int ndevs, uint32_t iosize, uint32_t qdepth,
			 uint8_t opcode, uint32_t nqueues, void ***bufs, void ***prp_bufs,
			 union xnvme_spec_sqe *h_cmds)
{
	struct xnvme_dev *dev;
	uint32_t nsid, qi;
	uint16_t nlb;
	int err;

	for (int d = 0; d < ndevs; d++) {
		dev = devs[d];
		nsid = xnvme_dev_get_nsid(dev);
		nlb = (uint16_t)(iosize / xnvme_dev_get_geo(dev)->lba_nbytes) - 1;

		for (uint32_t q = 0; q < nqueues; q++) {
			qi = (uint32_t)d * nqueues + q;

			err = xnvmeperf_hip_fill_cmds(dev, iosize, qdepth, opcode, nsid, nlb,
						      bufs[qi], prp_bufs[qi],
						      h_cmds + qi * qdepth);
			if (err) {
				xnvme_cli_perr("Failed: xnvmeperf_hip_fill_cmds()", err);
				return err;
			}
		}
	}
	return 0;
}

/**
 * Creates queues and allocates I/O buffers for all devices. On partial failure
 * the successfully created resources are left in place for the caller to tear
 * down via xnvmeperf_hip_cleanup().
 */
static int
xnvmeperf_hip_setup(struct xnvme_dev **devs, int ndevs, uint32_t iosize, uint32_t qdepth,
		    uint32_t nqueues, struct xnvme_hip_queue **h_qps, void ***bufs,
		    void ***prp_bufs, uint64_t *h_nblocks)
{
	struct xnvme_dev *dev;
	uint64_t nblocks;
	uint32_t qi;
	int err;

	for (int d = 0; d < ndevs; d++) {
		dev = devs[d];
		nblocks = xnvme_dev_get_geo(dev)->tbytes / iosize;
		if ((uint64_t)nqueues * qdepth > nblocks) {
			fprintf(stderr, "Error: device %d has %lu IO slots but need %u\n", d,
				(unsigned long)nblocks, nqueues * qdepth);
			return -EINVAL;
		}

		for (uint32_t q = 0; q < nqueues; q++) {
			qi = (uint32_t)d * nqueues + q;

			if (h_nblocks) {
				h_nblocks[qi] = nblocks;
			}

			err = xnvme_hip_queue_create(dev, (uint16_t)qdepth, &h_qps[qi]);
			if (err) {
				xnvme_cli_perr("Failed: xnvme_hip_queue_create()", err);
				return err;
			}

			err = xnvmeperf_hip_alloc_bufs(dev, iosize, qdepth, &bufs[qi],
						       &prp_bufs[qi]);
			if (err) {
				xnvme_cli_perr("Failed: xnvmeperf_hip_alloc_bufs()", err);
				return err;
			}
		}
	}
	return 0;
}

/* Safe to call with NULL per-slot entries; designed for partial-setup teardown. */
static void
xnvmeperf_hip_cleanup(struct xnvme_dev **devs, int ndevs, uint32_t nqueues, uint32_t qdepth,
		      struct xnvme_hip_queue **h_qps, void ***bufs, void ***prp_bufs)
{
	struct xnvme_dev *dev;
	uint32_t qi;

	for (int d = 0; d < ndevs; d++) {
		dev = devs[d];

		for (uint32_t q = 0; q < nqueues; q++) {
			qi = (uint32_t)d * nqueues + q;

			if (bufs && bufs[qi]) {
				for (uint32_t i = 0; i < qdepth; i++) {
					if (bufs[qi][i]) {
						xnvme_buf_free(dev, bufs[qi][i]);
					}
					if (prp_bufs && prp_bufs[qi] && prp_bufs[qi][i]) {
						xnvme_buf_free(dev, prp_bufs[qi][i]);
					}
				}
				free(bufs[qi]);
			}
			if (prp_bufs && prp_bufs[qi]) {
				free(prp_bufs[qi]);
			}
			if (h_qps && h_qps[qi]) {
				xnvme_hip_queue_destroy(dev, h_qps[qi]);
			}
		}
	}
}

/**
 * Launches one HIP block per queue and runs for runtime_secs. Selects the
 * random kernel when h_seeds is non-NULL, sequential otherwise.
 */
static int
xnvmeperf_hip_launch(struct xnvme_hip_queue **h_qps, union xnvme_spec_sqe *h_cmds,
		     uint64_t *h_seeds, uint32_t nqueues, uint64_t *h_nblocks, uint16_t nlbas,
		     uint32_t runtime_secs, unsigned int qdepth, uint64_t *h_rounds,
		     uint64_t *h_failed, float *elapsed_ms)
{
	struct xnvme_hip_queue **d_qps = NULL;
	union xnvme_spec_sqe *d_cmds = NULL;
	uint64_t *d_seeds = NULL, *d_nblocks = NULL, *d_rounds = NULL, *d_failed = NULL;
	void *d_stop;
	int *h_stop = NULL;
	hipEvent_t t0 = NULL, t1 = NULL;
	hipError_t herr;

	herr = hip_upload((void **)&d_qps, h_qps, nqueues * sizeof(*d_qps));
	if (herr) {
		goto done;
	}

	herr = hip_upload((void **)&d_cmds, h_cmds, nqueues * qdepth * sizeof(*d_cmds));
	if (herr) {
		goto done;
	}

	herr = hip_upload((void **)&d_nblocks, h_nblocks, nqueues * sizeof(*d_nblocks));
	if (herr) {
		goto done;
	}

	herr = hipMalloc((void **)&d_rounds, nqueues * sizeof(*d_rounds));
	if (herr) {
		fprintf(stderr, "Failed: hipMalloc(): %s\n", hipGetErrorString(herr));
		goto done;
	}

	herr = hipMalloc((void **)&d_failed, nqueues * sizeof(*d_failed));
	if (herr) {
		fprintf(stderr, "Failed: hipMalloc(): %s\n", hipGetErrorString(herr));
		goto done;
	}
	herr = hipMemset(d_failed, 0, nqueues * sizeof(*d_failed));
	if (herr) {
		fprintf(stderr, "Failed: hipMemset(): %s\n", hipGetErrorString(herr));
		goto done;
	}

	/* The kernel spins on this while the host writes it: coherent host memory, or
	 * the GPU may never see the write. */
	herr = hipHostMalloc((void **)&h_stop, sizeof(*h_stop),
			     hipHostMallocMapped | hipHostMallocCoherent);
	if (herr) {
		fprintf(stderr, "Failed: hipHostMalloc(): %s\n", hipGetErrorString(herr));
		goto done;
	}

	herr = hipHostGetDevicePointer(&d_stop, h_stop, 0);
	if (herr) {
		fprintf(stderr, "Failed: hipHostGetDevicePointer(): %s\n",
			hipGetErrorString(herr));
		goto done;
	}

	if (h_seeds) {
		herr = hip_upload((void **)&d_seeds, h_seeds, nqueues * qdepth * sizeof(*d_seeds));
		if (herr) {
			goto done;
		}
	}

	*h_stop = 0;

	herr = hipEventCreate(&t0);
	if (herr) {
		fprintf(stderr, "Failed: hipEventCreate(): %s\n", hipGetErrorString(herr));
		goto done;
	}
	herr = hipEventCreate(&t1);
	if (herr) {
		fprintf(stderr, "Failed: hipEventCreate(): %s\n", hipGetErrorString(herr));
		goto done;
	}
	herr = hipEventRecord(t0, 0);
	if (herr) {
		fprintf(stderr, "Failed: hipEventRecord(): %s\n", hipGetErrorString(herr));
		goto done;
	}

	if (h_seeds) {
		hipLaunchKernelGGL(xnvmeperf_hip_kernel_rand, dim3(nqueues), dim3(qdepth), 0, 0,
				   d_qps, d_cmds, d_nblocks, nlbas, d_seeds,
				   (volatile int *)d_stop, d_rounds, d_failed);
	} else {
		hipLaunchKernelGGL(xnvmeperf_hip_kernel_seq, dim3(nqueues), dim3(qdepth), 0, 0,
				   d_qps, d_cmds, d_nblocks, nlbas, (volatile int *)d_stop,
				   d_rounds, d_failed);
	}

	sleep(runtime_secs);
	*h_stop = 1;

	herr = hipEventRecord(t1, 0);
	if (herr) {
		fprintf(stderr, "Failed: hipEventRecord(): %s\n", hipGetErrorString(herr));
		goto done;
	}
	herr = hip_sync_check();
	if (!herr) {
		herr = hipEventElapsedTime(elapsed_ms, t0, t1);
		if (herr) {
			fprintf(stderr, "Failed: hipEventElapsedTime(): %s\n",
				hipGetErrorString(herr));
			goto done;
		}
		herr = hipMemcpy(h_rounds, d_rounds, nqueues * sizeof(*h_rounds),
				 hipMemcpyDeviceToHost);
		if (herr) {
			fprintf(stderr, "Failed: hipMemcpy(): %s\n", hipGetErrorString(herr));
			goto done;
		}
		herr = hipMemcpy(h_failed, d_failed, nqueues * sizeof(*h_failed),
				 hipMemcpyDeviceToHost);
		if (herr) {
			fprintf(stderr, "Failed: hipMemcpy(): %s\n", hipGetErrorString(herr));
			goto done;
		}
	}

done:
	if (t0) {
		(void)hipEventDestroy(t0);
	}
	if (t1) {
		(void)hipEventDestroy(t1);
	}
	(void)hipFree(d_seeds);
	(void)hipHostFree(h_stop);
	(void)hipFree(d_failed);
	(void)hipFree(d_rounds);
	(void)hipFree(d_nblocks);
	(void)hipFree(d_cmds);
	(void)hipFree(d_qps);

	/* Callers test `err < 0`, and hipError_t is positive */
	return herr ? -EIO : 0;
}

static int
xnvmeperf_hip_validate_lba(struct xnvme_dev **devs, const struct xnvmeperf_args *args)
{
	for (int d = 1; d < args->ndevs; d++) {
		if (xnvme_dev_get_geo(devs[d])->lba_nbytes !=
		    xnvme_dev_get_geo(devs[0])->lba_nbytes) {
			fprintf(stderr, "Error: device %s LBA size mismatch\n", args->dev_uris[d]);
			return -EINVAL;
		}
	}

	if (args->iosize % xnvme_dev_get_geo(devs[0])->lba_nbytes) {
		fprintf(stderr, "Error: iosize %u is not a multiple of LBA size %u\n",
			args->iosize, xnvme_dev_get_geo(devs[0])->lba_nbytes);
		return -EINVAL;
	}

	return 0;
}

extern "C" int
xnvmeperf_hip_run_io(struct xnvme_dev **devs, const struct xnvmeperf_args *args,
		     uint64_t *rounds_per_dev, uint64_t *failed_per_dev, float *elapsed_ms)
{
	struct xnvme_hip_queue **h_qps;
	union xnvme_spec_sqe *h_cmds;
	void ***bufs, ***prp_bufs;
	uint64_t *nblocks, *rounds, *failed, *h_seeds = NULL;
	uint32_t total_queues;
	uint16_t nlbas;
	uint8_t opcode;
	int random = 0, err = 0;

	switch (args->pattern) {
	case IOPATTERN_READ:
		opcode = XNVME_SPEC_NVM_OPC_READ;
		break;
	case IOPATTERN_WRITE:
		opcode = XNVME_SPEC_NVM_OPC_WRITE;
		break;
	case IOPATTERN_RANDREAD:
		opcode = XNVME_SPEC_NVM_OPC_READ;
		random = 1;
		break;
	case IOPATTERN_RANDWRITE:
		opcode = XNVME_SPEC_NVM_OPC_WRITE;
		random = 1;
		break;
	default:
		err = -EINVAL;
		xnvme_cli_perr("Error: unsupported pattern", err);
		return err;
	}

	err = xnvmeperf_hip_validate_lba(devs, args);
	if (err) {
		return err;
	}

	nlbas = (uint16_t)(args->iosize / xnvme_dev_get_geo(devs[0])->lba_nbytes);

	total_queues = (uint32_t)args->ndevs * args->nqueues;
	/* Flat arrays; device d owns slots [d*nqueues .. (d+1)*nqueues). */
	h_qps = (struct xnvme_hip_queue **)calloc(total_queues, sizeof(*h_qps));
	h_cmds = (union xnvme_spec_sqe *)calloc(total_queues * args->qdepth, sizeof(*h_cmds));
	bufs = (void ***)calloc(total_queues, sizeof(*bufs));
	prp_bufs = (void ***)calloc(total_queues, sizeof(*prp_bufs));
	nblocks = (uint64_t *)calloc(total_queues, sizeof(*nblocks));
	rounds = (uint64_t *)calloc(total_queues, sizeof(*rounds));
	failed = (uint64_t *)calloc(total_queues, sizeof(*failed));

	if (!h_qps || !h_cmds || !nblocks || !bufs || !prp_bufs || !rounds || !failed) {
		err = -ENOMEM;
		xnvme_cli_perr("Failed: calloc()", err);
		goto cleanup;
	}

	err = xnvmeperf_hip_setup(devs, args->ndevs, args->iosize, args->qdepth, args->nqueues,
				  h_qps, bufs, prp_bufs, nblocks);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_hip_setup()", err);
		goto cleanup;
	}

	err = xnvmeperf_hip_build_cmds(devs, args->ndevs, args->iosize, args->qdepth, opcode,
				       args->nqueues, bufs, prp_bufs, h_cmds);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_hip_build_cmds()", err);
		goto cleanup;
	}

	if (random) {
		h_seeds = (uint64_t *)malloc(total_queues * args->qdepth * sizeof(*h_seeds));
		if (!h_seeds) {
			err = -ENOMEM;
			xnvme_cli_perr("Failed: malloc()", err);
			goto cleanup;
		}

		for (uint32_t i = 0; i < total_queues * args->qdepth; i++) {
			h_seeds[i] = 0x12345678ULL + i * 0x9e3779b97f4a7c15ULL;
		}
	}

	err = xnvmeperf_hip_launch(h_qps, h_cmds, h_seeds, total_queues, nblocks, nlbas,
				   args->time, args->qdepth, rounds, failed, elapsed_ms);

	if (!err) {
		for (int d = 0; d < args->ndevs; d++) {
			rounds_per_dev[d] = 0;
			failed_per_dev[d] = 0;
			for (uint32_t q = 0; q < args->nqueues; q++) {
				rounds_per_dev[d] += rounds[(uint32_t)d * args->nqueues + q];
				failed_per_dev[d] += failed[(uint32_t)d * args->nqueues + q];
			}
		}
	}

cleanup:
	free(h_seeds);
	free(h_cmds);
	xnvmeperf_hip_cleanup(devs, args->ndevs, args->nqueues, args->qdepth, h_qps, bufs,
			      prp_bufs);
	free(bufs);
	free(prp_bufs);
	free(nblocks);
	free(rounds);
	free(failed);
	free(h_qps);
	return err;
}
