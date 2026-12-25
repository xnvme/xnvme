// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cuda.h>
#include <cuda_runtime.h>
/* The header zero-initialises its request with {0}, which g++ -Wextra reports in C++ */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <upcie/experimental/iommu_map_pa.h>
#pragma GCC diagnostic pop
#include "xnvme_cuda.h"

#define NSLOTS 64
#define SLOT_NBYTES (64 * 1024)
#define HOST_SLOT_NBYTES (16 * 1024)
#define CAPACITY_MAX 512
#define QSTRUCT_OFFSET (32 * 1024)
#define DOORBELL_OFFSET 0x1000
#define DOORBELL_NBYTES 4096
#define NDEVS 16
#define MIRROR_WARPS_PER_BLOCK 8

/* Set XNVME_CUDA_DEBUG in the environment to print why a call failed */
#define DBG(...)                                                       \
	do {                                                           \
		if (getenv("XNVME_CUDA_DEBUG")) {                      \
			fprintf(stderr, "# xnvme_cuda: " __VA_ARGS__); \
			fprintf(stderr, "\n");                         \
		}                                                      \
	} while (0)

/* The slot of the mirror kernel's table that one warp serves */
struct mirror_slot {
	const uint4 *cq_gpu;
	uint4 *cq_host;
	uint32_t depth;
	uint32_t gen; ///< Odd while the warp copies; the host bumps it to attach and detach
	uint32_t ack; ///< The generation the warp last let go of
	uint32_t rsvd[7];
};

struct mirror_table {
	int stop;
	int rsvd[15];
	struct mirror_slot slots[NSLOTS];
};

/* A device the pool is registered with, and its doorbells as the GPU reaches them */
struct devreg {
	struct xnvme_dev *dev; ///< NULL when the entry is free
	int refs;
	int db_refs;
	void *bar0;     ///< The first two pages of BAR0, mapped from sysfs
	CUdeviceptr db; ///< The doorbell page, as the GPU reaches it
	int imp_fd;     ///< The iommu_map_pa descriptor plus one; 0 when none
	uint64_t imp_handle;
};

struct xnvme_cuda_mirror {
	struct xnvme_dev *dev;
	int vslot; ///< The VRAM slot of the completion queue
	int hslot; ///< The host slot of the copy, and the warp copying it
};

struct qrec {
	struct xnvme_aisio_queue *queue; ///< NULL when the entry is free
	struct xnvme_dev *dev;
	struct xnvme_queue *xq; ///< The external queue at the controller
	struct xnvme_queue_info info;
	int sq_slot;
	int cq_slot;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
	CUcontext ctx;

	CUdeviceptr pool; ///< NSLOTS slots of VRAM, exported as one dma-buf
	int pool_fd;
	uint64_t pool_used;

	char *host; ///< NSLOTS slots of host memory for the copies
	CUdeviceptr host_dev;
	uint64_t host_used;

	struct devreg devs[NDEVS];
	struct qrec queues[NSLOTS];

	CUstream stream;
	CUdeviceptr table;
	uint32_t gen[NSLOTS];
	int nmirrors;
} g;

__global__ static void
_mirror_kernel(struct mirror_table *table)
{
	const uint32_t lane = threadIdx.x & 31;
	const uint32_t warp = blockIdx.x * (blockDim.x >> 5) + (threadIdx.x >> 5);
	volatile struct mirror_slot *slot = &table->slots[warp];

	while (!*(volatile int *)&table->stop) {
		const uint32_t gen = slot->gen;
		const uint4 *cq_gpu;
		uint4 *cq_host;
		uint32_t depth, head = 0, phase = 1, spins = 0;

		if (!(gen & 1)) {
			if (gen && !lane && slot->ack != gen - 1) {
				slot->ack = gen - 1;
			}
			__nanosleep(50000);
			continue;
		}
		cq_gpu = slot->cq_gpu;
		cq_host = slot->cq_host;
		depth = slot->depth;

		while (true) {
			uint32_t idx = head + lane, ph = phase, n;
			unsigned mask;
			uint4 v;

			if (idx >= depth) {
				idx -= depth;
				ph ^= 1;
			}
			v = __ldcv(&cq_gpu[lane < depth ? idx : 0]);
			mask = __ballot_sync(0xffffffffu, lane < depth && ((v.w >> 16) & 1) == ph);
			n = (mask == 0xffffffffu) ? 32 : (__ffs(~mask) - 1);
			if (lane < n) {
				__stcs(&cq_host[idx], v);
			}
			__syncwarp();
			head += n;
			if (head >= depth) {
				head -= depth;
				phase ^= 1;
			}
			if (!n) {
				__nanosleep(500);
				if (!(++spins & 1023) && slot->gen != gen) {
					break;
				}
			}
		}
		/* The host reuses the queues once it sees the ack, so the copies land first */
		__threadfence_system();
		__syncwarp();
		if (!lane) {
			slot->ack = gen;
		}
	}
}

static int
_ctx_enter(void)
{
	CUcontext cur = NULL;

	pthread_mutex_lock(&g_lock);
	if (!g.ctx) {
		if (cuCtxGetCurrent(&cur) != CUDA_SUCCESS || !cur) {
			cudaFree(0);
			if (cuCtxGetCurrent(&cur) != CUDA_SUCCESS || !cur) {
				pthread_mutex_unlock(&g_lock);
				return -ENODEV;
			}
		}
		g.ctx = cur;
	}
	if (cuCtxPushCurrent(g.ctx) != CUDA_SUCCESS) {
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}

	return 0;
}

static void
_ctx_leave(void)
{
	CUcontext prev;

	cuCtxPopCurrent(&prev);
	pthread_mutex_unlock(&g_lock);
}

static int
_slot_take(uint64_t *used)
{
	for (int i = 0; i < NSLOTS; ++i) {
		if (!(*used & (1ULL << i))) {
			*used |= 1ULL << i;
			return i;
		}
	}

	return -ENOSPC;
}

static CUdeviceptr
_vslot(int slot)
{
	return g.pool + (CUdeviceptr)slot * SLOT_NBYTES;
}

/* Allocated on first use and freed once nothing uses them: cuMemFree() waits for the device to
 * idle, which the mirror kernel never lets it do while it runs */
static int
_pools_get(void)
{
	if (!g.pool) {
		CUdeviceptr pool;
		int fd = -1;

		if (cuMemAlloc(&pool, (size_t)NSLOTS * SLOT_NBYTES) != CUDA_SUCCESS) {
			DBG("FAILED: cuMemAlloc(pool)");
			return -ENOMEM;
		}
		if (cuMemGetHandleForAddressRange(&fd, pool, (size_t)NSLOTS * SLOT_NBYTES,
						  CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD,
						  0) != CUDA_SUCCESS) {
			DBG("FAILED: cuMemGetHandleForAddressRange(pool)");
			cuMemFree(pool);
			return -ENOTSUP;
		}
		g.pool = pool;
		g.pool_fd = fd;
	}
	if (!g.host) {
		size_t nbytes = (size_t)NSLOTS * HOST_SLOT_NBYTES;
		void *host = NULL;

		if (posix_memalign(&host, 4096, nbytes)) {
			return -ENOMEM;
		}
		memset(host, 0, nbytes);
		if (cuMemHostRegister(host, nbytes, CU_MEMHOSTREGISTER_DEVICEMAP) !=
			    CUDA_SUCCESS ||
		    cuMemHostGetDevicePointer(&g.host_dev, host, 0) != CUDA_SUCCESS) {
			DBG("FAILED: registering the host slots");
			cuMemHostUnregister(host);
			free(host);
			return -EIO;
		}
		g.host = (char *)host;
	}

	return 0;
}

static void
_pools_put(void)
{
	if (g.pool_used || g.host_used || g.nmirrors) {
		return;
	}
	if (g.table) {
		const int stop = 1;

		cuMemcpyHtoD(g.table + offsetof(struct mirror_table, stop), &stop, sizeof(stop));
		cuStreamSynchronize(g.stream);
		cuStreamDestroy(g.stream);
		cuMemFree(g.table);
		g.table = 0;
		g.stream = NULL;
	}
	if (g.pool) {
		close(g.pool_fd);
		cuMemFree(g.pool);
		g.pool = 0;
	}
	if (g.host) {
		cuMemHostUnregister(g.host);
		free(g.host);
		g.host = NULL;
	}
}

/* The PCI address of the GPU of the current context, as struct xnvme_mem_info encodes it */
static int
_gpu_owner(uint32_t *owner)
{
	unsigned int domain, bus, device, function;
	char bdf[32] = {0};
	CUdevice cu_dev;

	if (cuCtxGetDevice(&cu_dev) || cuDeviceGetPCIBusId(bdf, sizeof(bdf), cu_dev) ||
	    (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus, &device, &function) != 4)) {
		return -ENODEV;
	}
	*owner = (domain << 16) | (bus << 8) | (device << 3) | function;

	return 0;
}

static struct devreg *
_devreg_get(struct xnvme_dev *dev)
{
	struct devreg *free_entry = NULL;
	int err;

	for (int i = 0; i < NDEVS; ++i) {
		if (g.devs[i].dev == dev) {
			g.devs[i].refs++;
			return &g.devs[i];
		}
		if (!g.devs[i].dev && !free_entry) {
			free_entry = &g.devs[i];
		}
	}
	if (!free_entry) {
		errno = ENOSPC;
		return NULL;
	}

	{
		struct xnvme_mem_info mem = {};

		mem.kind = XNVME_MEM_KIND_DEVICE;
		mem.va = (uint64_t)g.pool;
		mem.nbytes = (uint64_t)NSLOTS * SLOT_NBYTES;
		mem.dmabuf_fd = g.pool_fd;
		err = _gpu_owner(&mem.owner);
		err = err ? err : xnvme_buf_register_dmabuf(dev, &mem);
	}
	if (err) {
		DBG("FAILED: xnvme_buf_register_dmabuf(pool); err(%d)", err);
		errno = -err;
		return NULL;
	}
	memset(free_entry, 0, sizeof(*free_entry));
	free_entry->dev = dev;
	free_entry->refs = 1;

	return free_entry;
}

static void
_devreg_put(struct devreg *reg)
{
	if (--reg->refs) {
		return;
	}
	xnvme_buf_unregister(reg->dev, (void *)g.pool);
	memset(reg, 0, sizeof(*reg));
}

static int
_sysfs_read(const char *bdf, const char *name, char *buf, size_t nbytes)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/%s", bdf, name);
	f = fopen(path, "r");
	if (!f) {
		return -errno;
	}
	if (!fgets(buf, (int)nbytes, f)) {
		buf[0] = 0;
	}
	fclose(f);

	return 0;
}

/* Where the GPU's IOMMU domain translates, the bus address the GPU writes the doorbells at is
 * the physical address of BAR0, so that address is mapped to itself in the GPU's domain */
static int
_doorbells_reach(struct devreg *reg, uint64_t db_phys)
{
	char gpu_bdf[32] = {0}, type[32] = {0};
	uint64_t handle = 0;
	CUdevice cu_dev;
	int fd, err;

	if (cuCtxGetDevice(&cu_dev) || cuDeviceGetPCIBusId(gpu_bdf, sizeof(gpu_bdf), cu_dev)) {
		return -ENODEV;
	}
	for (char *c = gpu_bdf; *c; ++c) {
		*c = (char)tolower((unsigned char)*c);
	}
	if (_sysfs_read(gpu_bdf, "iommu_group/type", type, sizeof(type)) ||
	    strncmp(type, "DMA", 3)) {
		return 0;
	}

	fd = iommu_map_pa_open();
	if (fd < 0) {
		DBG("FAILED: iommu_map_pa_open(); the domain of %s translates; err(%d)", gpu_bdf,
		    fd);
		return fd;
	}
	err = iommu_map_pa_add(fd, gpu_bdf, -1, db_phys, DOORBELL_NBYTES, 1, &db_phys,
			       IOMMU_MAP_PA_PROT_READ | IOMMU_MAP_PA_PROT_WRITE, &handle);
	if (err == -EADDRINUSE && getenv("XNVME_CUDA_DOORBELL_SHARE")) {
		/* Mapped by another process using the same controller from this GPU */
		handle = 0;
		err = 0;
	}
	if (err) {
		DBG("FAILED: mapping the doorbells (0x%" PRIx64 ") for %s; err(%d)", db_phys,
		    gpu_bdf, err);
		close(fd);
		return err;
	}
	reg->imp_fd = fd + 1;
	reg->imp_handle = handle;

	return 0;
}

static void
_doorbells_put(struct devreg *reg)
{
	if (--reg->db_refs) {
		return;
	}
	cuMemHostUnregister((char *)reg->bar0 + DOORBELL_OFFSET);
	munmap(reg->bar0, DOORBELL_OFFSET + DOORBELL_NBYTES);
	if (reg->imp_fd) {
		if (reg->imp_handle) {
			iommu_map_pa_del(reg->imp_fd - 1, reg->imp_handle);
		}
		close(reg->imp_fd - 1);
	}
	reg->bar0 = NULL;
	reg->db = 0;
	reg->imp_fd = 0;
	reg->imp_handle = 0;
}

static int
_doorbells_get(struct devreg *reg)
{
	const char *bdf = xnvme_dev_get_ident(reg->dev)->uri;
	char line[128], path[512];
	uint64_t bar0_phys = 0;
	void *bar0;
	int fd, err;

	if (reg->db_refs) {
		reg->db_refs++;
		return 0;
	}

	err = _sysfs_read(bdf, "resource", line, sizeof(line));
	if (err || sscanf(line, "%" SCNx64, &bar0_phys) != 1 || !bar0_phys) {
		DBG("FAILED: reading BAR0 of %s", bdf);
		return -ENODEV;
	}
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		DBG("FAILED: open(%s); errno(%d)", path, errno);
		return -EPERM;
	}
	bar0 = mmap(NULL, DOORBELL_OFFSET + DOORBELL_NBYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
		    fd, 0);
	close(fd);
	if (bar0 == MAP_FAILED) {
		DBG("FAILED: mmap(%s); errno(%d)", path, errno);
		return -EPERM;
	}
	if (cuMemHostRegister((char *)bar0 + DOORBELL_OFFSET, DOORBELL_NBYTES,
			      CU_MEMHOSTREGISTER_IOMEMORY) != CUDA_SUCCESS) {
		DBG("FAILED: cuMemHostRegister(doorbells, IOMEMORY)");
		munmap(bar0, DOORBELL_OFFSET + DOORBELL_NBYTES);
		return -ENOTSUP;
	}
	reg->bar0 = bar0;
	reg->db_refs = 1;
	if (cuMemHostGetDevicePointer(&reg->db, (char *)bar0 + DOORBELL_OFFSET, 0) !=
	    CUDA_SUCCESS) {
		DBG("FAILED: cuMemHostGetDevicePointer(doorbells)");
		_doorbells_put(reg);
		return -ENOTSUP;
	}
	err = _doorbells_reach(reg, bar0_phys + DOORBELL_OFFSET);
	if (err) {
		_doorbells_put(reg);
		return err;
	}

	return 0;
}

static int
_is_upcie(struct xnvme_dev *dev)
{
	const struct xnvme_opts *opts = xnvme_dev_get_opts(dev);

	return opts && !strcmp(opts->be, "upcie");
}

extern "C" int
xnvme_cuda_queue_create(struct xnvme_dev *dev, uint32_t capacity, struct xnvme_aisio_queue **queue)
{
	struct xnvme_aisio_queue host = {};
	uint32_t owner = 0;
	struct devreg *reg = NULL;
	struct qrec *rec = NULL;
	int db = 0, err;

	if (!dev || !queue || !capacity || capacity > CAPACITY_MAX ||
	    (capacity & (capacity - 1))) {
		return -EINVAL;
	}
	if (!_is_upcie(dev)) {
		return -ENOTSUP;
	}
	err = _ctx_enter();
	if (err) {
		return err;
	}

	for (int i = 0; i < NSLOTS; ++i) {
		if (!g.queues[i].queue) {
			rec = &g.queues[i];
			break;
		}
	}
	if (!rec) {
		err = -ENOSPC;
		goto exit;
	}
	memset(rec, 0, sizeof(*rec));
	rec->sq_slot = rec->cq_slot = -1;

	err = _pools_get();
	if (err) {
		goto failed;
	}
	rec->sq_slot = _slot_take(&g.pool_used);
	rec->cq_slot = rec->sq_slot < 0 ? -1 : _slot_take(&g.pool_used);
	if (rec->cq_slot < 0) {
		err = -ENOSPC;
		goto failed;
	}
	if (cuMemsetD8(_vslot(rec->sq_slot), 0, SLOT_NBYTES) != CUDA_SUCCESS ||
	    cuMemsetD8(_vslot(rec->cq_slot), 0, SLOT_NBYTES) != CUDA_SUCCESS) {
		err = -EIO;
		goto failed;
	}

	reg = _devreg_get(dev);
	if (!reg) {
		err = -errno;
		goto failed;
	}
	{
		struct xnvme_queue_opts qopts = {};

		qopts.capacity = capacity;
		qopts.external = true;
		qopts.sq = (void *)_vslot(rec->sq_slot);
		qopts.cq = (void *)_vslot(rec->cq_slot);
		err = xnvme_queue_create(dev, &qopts, &rec->xq);
	}
	if (err) {
		DBG("FAILED: xnvme_queue_create(external); err(%d)", err);
		rec->xq = NULL;
		goto failed;
	}
	err = xnvme_queue_get_info(rec->xq, &rec->info);
	if (err) {
		DBG("FAILED: xnvme_queue_get_info(); err(%d)", err);
		goto failed;
	}
	if (rec->info.nvme.cqdb + 4 > DOORBELL_NBYTES) {
		DBG("FAILED: the doorbells of queue(%u) lie past the page", rec->info.nvme.qid);
		err = -EPROTO;
		goto failed;
	}
	/* The GPU reaches its own memory, and the doorbells through the mapping of BAR0 below */
	err = _gpu_owner(&owner);
	err = err ? err : xnvme_aisio_queue_check(&rec->info, owner, XNVME_AISIO_REACH_MMIO);
	if (err) {
		DBG("FAILED: xnvme_aisio_queue_check(); err(%d)", err);
		goto failed;
	}
	err = _doorbells_get(reg);
	if (err) {
		goto failed;
	}
	db = 1;

	err = xnvme_aisio_queue_init(&host, &rec->info, rec->info.sq.va, rec->info.cq.va,
				     (uint64_t)reg->db);
	if (err) {
		DBG("FAILED: xnvme_aisio_queue_init(); err(%d)", err);
		goto failed;
	}
	rec->queue = (struct xnvme_aisio_queue *)(_vslot(rec->cq_slot) + QSTRUCT_OFFSET);
	if (cuMemcpyHtoD((CUdeviceptr)rec->queue, &host, sizeof(host)) != CUDA_SUCCESS) {
		err = -EIO;
		goto failed;
	}
	rec->dev = dev;
	*queue = rec->queue;
	goto exit;

failed:
	if (db) {
		_doorbells_put(reg);
	}
	if (rec && rec->xq) {
		xnvme_queue_delete(rec->xq);
	}
	if (reg) {
		_devreg_put(reg);
	}
	if (rec) {
		if (rec->sq_slot >= 0) {
			g.pool_used &= ~(1ULL << rec->sq_slot);
		}
		if (rec->cq_slot >= 0) {
			g.pool_used &= ~(1ULL << rec->cq_slot);
		}
		memset(rec, 0, sizeof(*rec));
	}
	_pools_put();
exit:
	_ctx_leave();

	return err;
}

extern "C" int
xnvme_cuda_queue_delete(struct xnvme_dev *dev, struct xnvme_aisio_queue *queue)
{
	struct qrec *rec = NULL;
	int err;

	if (!dev || !queue) {
		return -EINVAL;
	}
	err = _ctx_enter();
	if (err) {
		return err;
	}
	for (int i = 0; i < NSLOTS; ++i) {
		if (g.queues[i].queue == queue && g.queues[i].dev == dev) {
			rec = &g.queues[i];
			break;
		}
	}
	if (!rec) {
		err = -EINVAL;
		goto exit;
	}

	err = xnvme_queue_delete(rec->xq);
	for (int i = 0; i < NDEVS; ++i) {
		if (g.devs[i].dev == dev) {
			_doorbells_put(&g.devs[i]);
			_devreg_put(&g.devs[i]);
			break;
		}
	}
	g.pool_used &= ~((1ULL << rec->sq_slot) | (1ULL << rec->cq_slot));
	memset(rec, 0, sizeof(*rec));
	_pools_put();

exit:
	_ctx_leave();

	return err;
}

static CUdeviceptr
_mirror_field(int idx, size_t offset)
{
	return g.table + offsetof(struct mirror_table, slots) + idx * sizeof(struct mirror_slot) +
	       offset;
}

static int
_mirror_launch(void)
{
	cudaError_t cerr;

	if (g.table) {
		return 0;
	}
	if (cuMemAlloc(&g.table, sizeof(struct mirror_table)) != CUDA_SUCCESS) {
		g.table = 0;
		return -ENOMEM;
	}
	if (cuStreamCreate(&g.stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
		DBG("FAILED: cuStreamCreate()");
		cuMemFree(g.table);
		g.table = 0;
		return -EIO;
	}
	if (cuMemsetD8(g.table, 0, sizeof(struct mirror_table)) != CUDA_SUCCESS) {
		DBG("FAILED: cuMemsetD8(table)");
		goto failed;
	}
	memset(g.gen, 0, sizeof(g.gen));

	_mirror_kernel<<<NSLOTS / MIRROR_WARPS_PER_BLOCK, 32 * MIRROR_WARPS_PER_BLOCK, 0,
			 (cudaStream_t)g.stream>>>((struct mirror_table *)g.table);
	cerr = cudaGetLastError();
	if (cerr != cudaSuccess) {
		DBG("FAILED: launching the mirror kernel: %s", cudaGetErrorString(cerr));
		goto failed;
	}

	return 0;

failed:
	cuStreamDestroy(g.stream);
	cuMemFree(g.table);
	g.table = 0;
	g.stream = NULL;

	return -EIO;
}

extern "C" int
xnvme_cuda_mirror_create(struct xnvme_dev *dev, struct xnvme_queue_opts *opts,
			 struct xnvme_cuda_mirror **mirror)
{
	struct xnvme_cuda_mirror *m;
	struct mirror_slot slot = {};
	struct devreg *reg = NULL;
	uint32_t depth;
	int err;

	if (!dev || !opts || !mirror || !opts->capacity || opts->capacity > CAPACITY_MAX ||
	    (opts->capacity & (opts->capacity - 1))) {
		return -EINVAL;
	}
	if (!_is_upcie(dev)) {
		return -ENOTSUP;
	}
	depth = opts->capacity + 1;
	m = (struct xnvme_cuda_mirror *)calloc(1, sizeof(*m));
	if (!m) {
		return -ENOMEM;
	}
	m->vslot = m->hslot = -1;

	err = _ctx_enter();
	if (err) {
		free(m);
		return err;
	}
	err = _pools_get();
	if (err) {
		goto failed;
	}
	m->vslot = _slot_take(&g.pool_used);
	m->hslot = m->vslot < 0 ? -1 : _slot_take(&g.host_used);
	if (m->hslot < 0) {
		err = -ENOSPC;
		goto failed;
	}
	if (cuMemsetD8(_vslot(m->vslot), 0, SLOT_NBYTES) != CUDA_SUCCESS) {
		DBG("FAILED: cuMemsetD8(cq)");
		err = -EIO;
		goto failed;
	}
	memset(g.host + (size_t)m->hslot * HOST_SLOT_NBYTES, 0, HOST_SLOT_NBYTES);

	reg = _devreg_get(dev);
	if (!reg) {
		err = -errno;
		goto failed;
	}
	err = _mirror_launch();
	if (err) {
		goto failed;
	}

	/* The pointers are in place before the generation turns odd */
	slot.cq_gpu = (const uint4 *)_vslot(m->vslot);
	slot.cq_host = (uint4 *)(g.host_dev + (CUdeviceptr)m->hslot * HOST_SLOT_NBYTES);
	slot.depth = depth;
	if (cuMemcpyHtoD(_mirror_field(m->hslot, 0), &slot, offsetof(struct mirror_slot, gen)) !=
	    CUDA_SUCCESS) {
		err = -EIO;
		goto failed;
	}
	g.gen[m->hslot]++;
	if (cuMemcpyHtoD(_mirror_field(m->hslot, offsetof(struct mirror_slot, gen)),
			 &g.gen[m->hslot], sizeof(uint32_t)) != CUDA_SUCCESS) {
		g.gen[m->hslot]--;
		err = -EIO;
		goto failed;
	}
	g.nmirrors++;

	m->dev = dev;
	opts->cq = (void *)_vslot(m->vslot);
	opts->cq_mirror = g.host + (size_t)m->hslot * HOST_SLOT_NBYTES;
	*mirror = m;
	_ctx_leave();

	return 0;

failed:
	if (reg) {
		_devreg_put(reg);
	}
	if (m->vslot >= 0) {
		g.pool_used &= ~(1ULL << m->vslot);
	}
	if (m->hslot >= 0) {
		g.host_used &= ~(1ULL << m->hslot);
	}
	_pools_put();
	_ctx_leave();
	free(m);

	return err;
}

extern "C" int
xnvme_cuda_mirror_delete(struct xnvme_dev *dev, struct xnvme_cuda_mirror *mirror)
{
	uint32_t gen, ack = 0;
	int err;

	if (!dev || !mirror || mirror->dev != dev) {
		return -EINVAL;
	}
	err = _ctx_enter();
	if (err) {
		return err;
	}

	gen = g.gen[mirror->hslot]++;
	cuMemcpyHtoD(_mirror_field(mirror->hslot, offsetof(struct mirror_slot, gen)),
		     &g.gen[mirror->hslot], sizeof(uint32_t));
	do {
		usleep(100);
		if (cuMemcpyDtoH(&ack,
				 _mirror_field(mirror->hslot, offsetof(struct mirror_slot, ack)),
				 sizeof(ack)) != CUDA_SUCCESS) {
			err = -EIO;
			break;
		}
	} while (ack != gen);
	g.nmirrors--;

	for (int i = 0; i < NDEVS; ++i) {
		if (g.devs[i].dev == dev) {
			_devreg_put(&g.devs[i]);
			break;
		}
	}
	g.pool_used &= ~(1ULL << mirror->vslot);
	g.host_used &= ~(1ULL << mirror->hslot);
	_pools_put();
	_ctx_leave();
	free(mirror);

	return err;
}
