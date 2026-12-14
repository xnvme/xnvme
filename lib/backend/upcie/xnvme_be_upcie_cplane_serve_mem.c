// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve_mem.h>

/* Client payloads are carved from granules of their own, apart from queue memory; the granules
 * are guarded by g_upcie_rte.mem.lock, as the heap is */
#define PAYLOAD_GRANULE (2ULL * 1024 * 1024)

/*
 * Granules carved for client payloads. A drive writing payloads into the 2 MiB page that
 * holds its queues is measurably slower, and first-fit put them there, into the holes
 * the identify payloads leave while a client connects.
 */
static struct payload_granule {
	size_t base; /* Heap offset of the granule, aligned to PAYLOAD_GRANULE */
	size_t used; /* How much of it has been handed out */
	int nallocs; /* Live allocations in it; the granule goes back at zero */
} *g_payload;
static int g_payload_nslots;

static int
_xnvme_be_upcie_cplane_serve_buf_alloc(size_t nbytes, size_t align, uint64_t *offset,
				       uint64_t *alloc_nbytes)
{
	const size_t heap_align = dmamem_heap_alignment(&g_upcie_rte.mem.heap);
	size_t at, want;
	int free_slot = -1;
	int err;

	if (!nbytes || !offset || (align & (align - 1))) {
		return -EINVAL;
	}
	if (!g_upcie_rte.mem.heap_alive) {
		return -ENOTCONN;
	}

	/* A granule or more already gets pages of its own, as does an alignment the granules
	 * cannot give */
	if ((nbytes >= PAYLOAD_GRANULE) || (align > PAYLOAD_GRANULE)) {
		align = (align > PAYLOAD_GRANULE) ? align : PAYLOAD_GRANULE;
		err = dmamem_heap_alloc_aligned(&g_upcie_rte.mem.heap, nbytes, align, &at);
		if (err) {
			XNVME_DEBUG("FAILED: dmamem_heap_alloc_aligned(%zu); err(%d)", nbytes,
				    err);
			return err;
		}

		*offset = at;
		if (alloc_nbytes) {
			*alloc_nbytes = ((nbytes + heap_align - 1) / heap_align) * heap_align;
		}

		return 0;
	}

	align = (align > 64) ? align : 64;
	want = (nbytes + 63) & ~(size_t)63;

	for (int i = 0; i < g_payload_nslots; ++i) {
		size_t used = (g_payload[i].used + align - 1) & ~(align - 1);

		if (!g_payload[i].nallocs) {
			free_slot = (free_slot < 0) ? i : free_slot;
			continue;
		}
		if ((used <= PAYLOAD_GRANULE) && ((PAYLOAD_GRANULE - used) >= want)) {
			*offset = g_payload[i].base + used;
			g_payload[i].used = used + want;
			g_payload[i].nallocs++;
			if (alloc_nbytes) {
				*alloc_nbytes = want;
			}

			return 0;
		}
	}

	if (free_slot < 0) {
		int nslots = g_payload_nslots ? g_payload_nslots * 2 : 64;
		struct payload_granule *grown;

		grown = realloc(g_payload, nslots * sizeof(*grown));
		if (!grown) {
			XNVME_DEBUG("FAILED: realloc(payload granules: %d)", nslots);
			return -ENOMEM;
		}
		memset(&grown[g_payload_nslots], 0, (nslots - g_payload_nslots) * sizeof(*grown));

		free_slot = g_payload_nslots;
		g_payload = grown;
		g_payload_nslots = nslots;
	}

	err = dmamem_heap_alloc_aligned(&g_upcie_rte.mem.heap, PAYLOAD_GRANULE, PAYLOAD_GRANULE,
					&at);
	if (err) {
		XNVME_DEBUG("FAILED: dmamem_heap_alloc_aligned(granule); err(%d)", err);
		return err;
	}

	g_payload[free_slot].base = at;
	g_payload[free_slot].used = want;
	g_payload[free_slot].nallocs = 1;

	*offset = at;
	if (alloc_nbytes) {
		*alloc_nbytes = want;
	}

	return 0;
}

int
xnvme_be_upcie_cplane_serve_buf_alloc(size_t nbytes, size_t align, uint64_t *offset,
				      uint64_t *alloc_nbytes)
{
	int err;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = _xnvme_be_upcie_cplane_serve_buf_alloc(nbytes, align, offset, alloc_nbytes);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return err;
}

static int
_xnvme_be_upcie_cplane_serve_buf_free(uint64_t offset)
{
	if (!g_upcie_rte.mem.heap_alive) {
		return -ENOTCONN;
	}

	for (int i = 0; i < g_payload_nslots; ++i) {
		if (!g_payload[i].nallocs || (offset < g_payload[i].base) ||
		    (offset >= (g_payload[i].base + PAYLOAD_GRANULE))) {
			continue;
		}

		/* Bump-allocated, so the granule goes back with its last allocation */
		if (--g_payload[i].nallocs) {
			return 0;
		}

		dmamem_heap_free(&g_upcie_rte.mem.heap, g_payload[i].base);
		g_payload[i].base = 0;
		g_payload[i].used = 0;

		return 0;
	}

	dmamem_heap_free(&g_upcie_rte.mem.heap, offset);

	return 0;
}

int
xnvme_be_upcie_cplane_serve_buf_free(uint64_t offset)
{
	int err;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	err = _xnvme_be_upcie_cplane_serve_buf_free(offset);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return err;
}

/* The description `reg` resolves through on the server: a table of `nphys` granules where `phys`
 * is given, else `nbytes` from `iova` */
static int
_registration_own(struct xnvme_be_upcie_cplane_registration *reg, uint64_t nbytes, uint64_t iova,
		  uint32_t page_size, uint32_t nphys, const uint64_t *phys)
{
	struct hostmem_shared_desc *desc;

	desc = calloc(1, hostmem_shared_desc_nbytes(phys ? nphys : 0));
	if (!desc) {
		return -ENOMEM;
	}

	if (phys) {
		desc->version = HOSTMEM_SHARED_DESC_VERSION;
		desc->kind = HOSTMEM_SHARED_LUT;
		desc->nbytes = nbytes;
		desc->nphys = nphys;
		desc->gran_shift = (uint32_t)XNVME_ILOG2(page_size);
		memcpy(desc->phys, phys, sizeof(*phys) * nphys);
	} else {
		hostmem_shared_desc_fill_arithmetic(desc, nbytes, iova);
	}
	reg->desc = desc;

	return 0;
}

static int
_registration_lut(struct xnvme_be_upcie_cplane_registration *reg, uint64_t nbytes,
		  uint32_t page_size, uint32_t nphys, const uint64_t *phys)
{
	struct hostmem_shared_desc *desc;
	size_t desc_nbytes = hostmem_shared_desc_nbytes(nphys);
	uint64_t offset = 0;
	int err;

	err = _registration_own(reg, nbytes, 0, page_size, nphys, phys);
	if (err) {
		return err;
	}

	err = xnvme_be_upcie_cplane_serve_buf_alloc(desc_nbytes, 0, &offset, NULL);
	if (err) {
		XNVME_DEBUG("FAILED: no room for a description of %u granules", nphys);
		return err;
	}

	desc = (void *)((char *)g_upcie_rte.aspace.mem.dmem.base_va + offset);
	memcpy(desc, reg->desc, desc_nbytes);

	reg->desc_offset = offset;

	return 0;
}

/*
 * Guards the registrations: g_iova_range, g_imp_refs, g_regions and g_file_maps. Taken without
 * xnvme_lock(), so a registration does not wait for an admin command; heap memory for a
 * description is taken under it, with g_upcie_rte.mem.lock.
 */
static pthread_mutex_t g_register_lock = PTHREAD_MUTEX_INITIALIZER;

static struct xnvme_be_upcie_iova_range g_iova_range;
static int g_imp_refs;

static int
_imp_get(const char *bdf)
{
	int err;

	if (g_imp_refs) {
		err = xnvme_be_upcie_iova_range_attach(&g_iova_range, bdf);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_iova_range_attach(%s); err(%d)", bdf,
				    err);
			return err;
		}
		++g_imp_refs;

		return 0;
	}

	err = xnvme_be_upcie_iova_range_open(&g_iova_range, bdf);
	if (err) {
		return err;
	}

	g_imp_refs = 1;

	return 0;
}

static void
_imp_put(void)
{
	if (g_imp_refs && !--g_imp_refs) {
		xnvme_be_upcie_iova_range_close(&g_iova_range);
	}
}

static struct _cplane_region {
	dev_t st_dev; ///< With st_ino, the dma-buf; its registrations keep it, and so the inode
	ino_t st_ino;
	uint64_t nbytes;
	uint32_t page_size;
	uint32_t access; ///< UPCIE_IPC_DMA_MAP_FLAG_READ and _WRITE

	uint64_t desc_offset;
	uint64_t handles[DMAMEM_IOMMU_MAP_PA_DEVS_MAX]; ///< By device of the range; 0 when shared
	uint32_t devs; ///< A bit per device of the range it is installed for
	int dev_refs[DMAMEM_IOMMU_MAP_PA_DEVS_MAX];
	uint64_t iova_base;
	int map_fd;
	int refs;
} g_regions[XNVME_BE_UPCIE_CPLANE_REGIONS_MAX];

static int
_imp_dev(const char *bdf)
{
	const struct dmamem_iommu_map_pa *imp = g_iova_range.imp;

	for (uint32_t d = 0; imp && (d < imp->nbdfs); ++d) {
		if (!strcmp(imp->bdfs[d], bdf)) {
			return (int)d;
		}
	}

	return -ENODEV;
}

static void
_region_term(struct _cplane_region *region)
{
	for (int d = 0; d < DMAMEM_IOMMU_MAP_PA_DEVS_MAX; ++d) {
		if ((region->devs & (1U << d)) && region->handles[d]) {
			iommu_map_pa_del(region->map_fd, region->handles[d]);
		}
	}
	if (region->desc_offset) {
		xnvme_be_upcie_cplane_serve_buf_free(region->desc_offset);
	}
	memset(region, 0, sizeof(*region));
}

/* Not the handle's own allocator: the regions are installed with iommu_map_pa_add()
 * directly, so it would hand every client the same IOVA */
static uint64_t
_region_iova_alloc(uint64_t nbytes, uint64_t align)
{
	const struct dmamem_iommu_map_pa *imp = g_iova_range.imp;
	uint64_t cand;
	int moved = 1;

	if (!imp || !align) {
		return 0;
	}

	cand = (imp->window_base + align - 1) & ~(align - 1);

	while (moved) {
		moved = 0;
		for (int i = 0; i < XNVME_BE_UPCIE_CPLANE_REGIONS_MAX; ++i) {
			const struct _cplane_region *region = &g_regions[i];

			if (!region->refs || !region->iova_base) {
				continue;
			}
			if ((cand < (region->iova_base + region->nbytes)) &&
			    ((cand + nbytes) > region->iova_base)) {
				cand = (region->iova_base + region->nbytes + align - 1) &
				       ~(align - 1);
				moved = 1;
			}
		}
		for (const struct dmamem_iommu_map_pa_mapping *m = imp->maps; m; m = m->next) {
			if ((cand < (m->iova_base + m->nbytes)) &&
			    ((cand + nbytes) > m->iova_base)) {
				cand = (m->iova_base + m->nbytes + align - 1) & ~(align - 1);
				moved = 1;
			}
		}
	}

	if ((cand < imp->window_base) ||
	    ((cand + nbytes) > (imp->window_base + imp->window_size))) {
		return 0;
	}

	return cand;
}

/* The region of the dma-buf `st`, or a free slot; two dma-bufs may share pages, so the pages do
 * not name one */
static struct _cplane_region *
_region_slot(const struct stat *st, uint64_t nbytes, uint32_t page_size, uint32_t access)
{
	struct _cplane_region *free_slot = NULL;

	for (int i = 0; i < XNVME_BE_UPCIE_CPLANE_REGIONS_MAX; ++i) {
		struct _cplane_region *region = &g_regions[i];

		if (region->refs && (region->st_dev == st->st_dev) &&
		    (region->st_ino == st->st_ino) && (region->nbytes == nbytes) &&
		    (region->page_size == page_size) && (region->access == access)) {
			return region;
		}
		if (!free_slot && !region->refs) {
			free_slot = region;
		}
	}

	return free_slot;
}

/* The last registration through a device takes the region out of its domain, unless a device
 * sharing the domain reaches the region through that mapping */
static void
_region_dev_put(struct _cplane_region *region, int dev)
{
	if (--region->dev_refs[dev]) {
		return;
	}

	if (region->handles[dev]) {
		for (int d = 0; d < DMAMEM_IOMMU_MAP_PA_DEVS_MAX; ++d) {
			if ((d != dev) && (region->devs & (1U << d)) && !region->handles[d]) {
				return;
			}
		}
		iommu_map_pa_del(region->map_fd, region->handles[dev]);
		region->handles[dev] = 0;
	}
	region->devs &= ~(1U << dev);
}

static int
_registration_arithmetic(struct xnvme_be_upcie_cplane_registration *reg, int dmabuf_fd,
			 uint64_t nbytes, uint32_t page_size, uint32_t access, uint32_t nphys,
			 const uint64_t *phys, const char *bdf)
{
	struct hostmem_shared_desc *desc;
	uint64_t iova_base, offset = 0;
	struct stat st;
	int dev, err;

	struct _cplane_region *region;

	if (fstat(dmabuf_fd, &st)) {
		err = -errno;
		XNVME_DEBUG("FAILED: fstat(dma-buf); err(%d)", err);
		return err;
	}

	err = _imp_get(bdf);
	if (err) {
		return err;
	}

	dev = _imp_dev(bdf);
	if (dev < 0) {
		XNVME_DEBUG("FAILED: %s is not a device of the range", bdf);
		_imp_put();
		return dev;
	}

	region = _region_slot(&st, nbytes, page_size, access);
	if (!region) {
		XNVME_DEBUG("FAILED: more than %d regions installed",
			    XNVME_BE_UPCIE_CPLANE_REGIONS_MAX);
		_imp_put();
		return -ENOSPC;
	}
	if (!region->refs) {
		iova_base = _region_iova_alloc(nbytes, page_size);
		if (!iova_base) {
			XNVME_DEBUG("FAILED: no room in the range for %" PRIu64 " bytes", nbytes);
			_imp_put();
			return -ENOSPC;
		}

		err = xnvme_be_upcie_cplane_serve_buf_alloc(sizeof(*desc), 0, &offset, NULL);
		if (err) {
			XNVME_DEBUG("FAILED: no room for a description; err(%d)", err);
			_imp_put();
			return err;
		}

		desc = (void *)((char *)g_upcie_rte.aspace.mem.dmem.base_va + offset);
		hostmem_shared_desc_fill_arithmetic(desc, nbytes, iova_base);

		region->st_dev = st.st_dev;
		region->st_ino = st.st_ino;
		region->nbytes = nbytes;
		region->page_size = page_size;
		region->access = access;
		region->iova_base = iova_base;
		region->desc_offset = offset;
		region->map_fd = g_iova_range.imp->fd;
	}

	/* Each controller translates through a domain of its own, so the region goes into the
	 * domain of every controller it is registered through, at the one IOVA */
	if (!(region->devs & (1U << dev))) {
		const uint32_t prot =
			((access & UPCIE_IPC_DMA_MAP_FLAG_READ) ? IOMMU_MAP_PA_PROT_READ : 0) |
			((access & UPCIE_IPC_DMA_MAP_FLAG_WRITE) ? IOMMU_MAP_PA_PROT_WRITE : 0);

		err = iommu_map_pa_add(region->map_fd, bdf, dmabuf_fd, region->iova_base,
				       page_size, nphys, phys, prot, &region->handles[dev]);
		if ((err == -EADDRINUSE) && region->devs) {
			/* A domain shared with a device it is installed for already */
			region->handles[dev] = 0;
			err = 0;
		}
		if (err) {
			XNVME_DEBUG("FAILED: iommu_map_pa_add(%s); err(%d)", bdf, err);
			if (!region->refs) {
				_region_term(region);
			}
			_imp_put();
			return err;
		}
		region->devs |= 1U << dev;
	}

	++region->dev_refs[dev];
	++region->refs;
	reg->dev = dev;
	reg->desc_offset = region->desc_offset;
	reg->region = (int)(region - g_regions);

	return _registration_own(reg, region->nbytes, region->iova_base, 0, 0, NULL);
}

/**
 * The DMA mask of a PCI device, in bits; 0 when it cannot be read
 *
 * A PCI device starts with 32 bits. The nvme driver widens the mask and uio_pci_generic sets
 * none, so a controller that nvme never bound keeps 32, and the kernel cannot map device
 * memory above 4 GiB for it.
 */
static int
_pci_dma_mask_bits(const char *bdf)
{
	char path[PATH_MAX];
	int bits = 0;
	FILE *file;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/dma_mask_bits", bdf);
	file = fopen(path, "r");
	if (!file) {
		return 0;
	}
	if (fscanf(file, "%d", &bits) != 1) {
		bits = 0;
	}
	fclose(file);

	return bits;
}

/*
 * The served controllers share one IOAS, so a dma-buf is mapped once for all of them. iommufd
 * holds a mapped dma-buf, so its inode names no other dma-buf while it has an entry here.
 */
static struct _cplane_file_map {
	dev_t st_dev;
	ino_t st_ino;
	uint64_t nbytes;
	uint32_t access; ///< UPCIE_IPC_DMA_MAP_FLAG_READ and _WRITE
	uint64_t iova;
	uint64_t desc_offset;
	int refs;
} g_file_maps[XNVME_BE_UPCIE_CPLANE_REGIONS_MAX];

/*
 * The dma-buf is mapped before fstat(), so the inode is looked up only for a descriptor the
 * kernel took as memory; fstat() of another file, as one of FUSE, can wait for its server
 */
static int
_registration_map_file(struct xnvme_be_upcie_cplane_registration *reg, int dmabuf_fd,
		       uint64_t nbytes, uint32_t access)
{
	struct _cplane_file_map *map = NULL;
	struct hostmem_shared_desc *desc;
	uint64_t iova = 0, offset = 0;
	struct stat st;
	int err;

	err = iommufd_ioas_map_file(
		&g_upcie_rte.aspace.iommufd, dmabuf_fd, 0, nbytes,
		((access & UPCIE_IPC_DMA_MAP_FLAG_READ) ? IOMMU_IOAS_MAP_READABLE : 0) |
			((access & UPCIE_IPC_DMA_MAP_FLAG_WRITE) ? IOMMU_IOAS_MAP_WRITEABLE : 0),
		&iova);
	if (err) {
		return err;
	}
	if (fstat(dmabuf_fd, &st)) {
		err = -errno;
		iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, iova, nbytes);
		return err;
	}

	/* A dma-buf mapped already is described once; the mapping just made goes again */
	for (int i = 0; i < XNVME_BE_UPCIE_CPLANE_REGIONS_MAX; ++i) {
		struct _cplane_file_map *cand = &g_file_maps[i];

		if (cand->refs && (cand->st_dev == st.st_dev) && (cand->st_ino == st.st_ino) &&
		    (cand->nbytes == nbytes) && (cand->access == access)) {
			iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, iova, nbytes);
			err = _registration_own(reg, cand->nbytes, cand->iova, 0, 0, NULL);
			if (err) {
				return err;
			}
			cand->refs++;
			reg->desc_offset = cand->desc_offset;
			reg->file_map = i;
			return 0;
		}
		if (!map && !cand->refs) {
			map = cand;
		}
	}
	if (!map) {
		XNVME_DEBUG("FAILED: more than %d dma-bufs mapped",
			    XNVME_BE_UPCIE_CPLANE_REGIONS_MAX);
		iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, iova, nbytes);
		return -ENOSPC;
	}

	err = xnvme_be_upcie_cplane_serve_buf_alloc(sizeof(*desc), 0, &offset, NULL);
	if (err) {
		XNVME_DEBUG("FAILED: no room for a description; err(%d)", err);
		iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, iova, nbytes);
		return err;
	}
	err = _registration_own(reg, nbytes, iova, 0, 0, NULL);
	if (err) {
		xnvme_be_upcie_cplane_serve_buf_free(offset);
		iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, iova, nbytes);
		return err;
	}
	desc = (void *)((char *)g_upcie_rte.aspace.mem.dmem.base_va + offset);
	hostmem_shared_desc_fill_arithmetic(desc, nbytes, iova);

	map->st_dev = st.st_dev;
	map->st_ino = st.st_ino;
	map->nbytes = nbytes;
	map->access = access;
	map->iova = iova;
	map->desc_offset = offset;
	map->refs = 1;

	reg->desc_offset = offset;
	reg->file_map = (int)(map - g_file_maps);

	return 0;
}

static void
_xnvme_be_upcie_cplane_serve_unregister_mem(struct xnvme_be_upcie_cplane_registration *reg);

static int
_xnvme_be_upcie_cplane_serve_register_mem(int dmabuf_fd, uint64_t nbytes, uint32_t page_size,
					  uint32_t access, const char *bdf,
					  struct xnvme_be_upcie_cplane_registration *out)
{
	const char *importer = NULL;
	uint64_t export_nbytes = 0;
	uint64_t *phys = NULL;
	uint32_t nphys;
	int import_fd, err;

	if ((dmabuf_fd < 0) || !nbytes || !page_size || !bdf || !out) {
		return -EINVAL;
	}
	if (!access || (access & ~(UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE))) {
		XNVME_DEBUG("FAILED: access(0x%x)", access);
		return -EINVAL;
	}
	if (!xnvme_is_pow2(page_size)) {
		XNVME_DEBUG("FAILED: page_size(%u) is not a power of two", page_size);
		return -EINVAL;
	}
	if (nbytes % page_size) {
		XNVME_DEBUG("FAILED: nbytes(%" PRIu64 ") is not a multiple of page_size(%u)",
			    nbytes, page_size);
		return -EINVAL;
	}
	if (nbytes / page_size > UINT32_MAX) {
		XNVME_DEBUG("FAILED: nbytes(%" PRIu64 ") is more pages than a table holds",
			    nbytes);
		return -EINVAL;
	}
	if (!g_upcie_rte.mem.heap_alive) {
		return -ENOTCONN;
	}

	memset(out, 0, sizeof(*out));
	out->map_fd = -1;
	out->region = -1;
	out->file_map = -1;

	if ((g_upcie_rte.aspace.kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) &&
	    (g_upcie_rte.dmabuf_map != XNVME_BE_UPCIE_DMABUF_MAP_PA)) {
		err = _registration_map_file(out, dmabuf_fd, nbytes, access);
		if (!err) {
			return 0;
		}
		if (g_upcie_rte.dmabuf_map == XNVME_BE_UPCIE_DMABUF_MAP_FILE) {
			XNVME_DEBUG("FAILED: IOMMU_IOAS_MAP_FILE of the dma-buf, with dmabuf_map "
				    "map_file; err(%d)",
				    err);
			return err;
		}
		XNVME_DEBUG(
			"INFO: IOMMU_IOAS_MAP_FILE failed for the dma-buf; err(%d); trying the "
			"dmabuf_import and iommu_map_pa modules",
			err);
	}

	/* Detaching closes the descriptor the import holds, and the caller still owns
	 * dmabuf_fd; sharing one number lets the detach close whatever reused it.
	 * Close-on-exec, as a descriptor received over the socket is */
	import_fd = fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
	if (import_fd < 0) {
		return -errno;
	}
	/* An exporter may move the memory to system RAM when the importer is not a PCI device.
	 * With vfio we map the physical addresses ourselves, which only the misc device gives */
	if ((g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_UIO_LUT) && (_pci_dma_mask_bits(bdf) > 32)) {
		importer = bdf;
	}
	err = dmabuf_import_attach_as(import_fd, importer, &out->dmabuf);
	if (err && importer) {
		XNVME_DEBUG("INFO: no import for %s, err(%d); importing for the misc device",
			    importer, err);
		importer = NULL;
		err = dmabuf_import_attach_as(import_fd, importer, &out->dmabuf);
	}
	if (err) {
		XNVME_DEBUG("FAILED: dmabuf_import_attach_as(%s); err(%d)",
			    importer ? importer : "misc", err);
		close(import_fd);
		return err;
	}
	out->attached = 1;

	/* dmabuf_get_granule_lut() does not compare the size of the dma-buf with nbytes */
	for (size_t i = 0; i < out->dmabuf.npages; ++i) {
		export_nbytes += out->dmabuf.pages[i].len;
	}
	if (export_nbytes != nbytes) {
		XNVME_DEBUG("FAILED: the dma-buf holds %" PRIu64 ", not nbytes(%" PRIu64 ")",
			    export_nbytes, nbytes);
		err = -EINVAL;
		goto failed;
	}

	nphys = (uint32_t)(nbytes / page_size);
	phys = calloc(nphys, sizeof(*phys));
	if (!phys) {
		err = -errno;
		goto failed;
	}

	/* The segments of a mapping need not end on a page; this follows a page into the next */
	err = dmabuf_get_granule_lut(&out->dmabuf, phys, nphys, page_size);
	if (err) {
		XNVME_DEBUG("FAILED: dmabuf_get_granule_lut(); err(%d)", err);
		goto failed;
	}

	if (g_upcie_rte.mode == XNVME_BE_UPCIE_MODE_UIO_LUT) {
		err = _registration_lut(out, nbytes, page_size, nphys, phys);
	} else {
		err = _registration_arithmetic(out, dmabuf_fd, nbytes, page_size, access, nphys,
					       phys, bdf);
	}
	if (err) {
		goto failed;
	}

	free(phys);

	return 0;

failed:
	free(phys);
	_xnvme_be_upcie_cplane_serve_unregister_mem(out);

	return err;
}

int
xnvme_be_upcie_cplane_serve_register_mem(int dmabuf_fd, uint64_t nbytes, uint32_t page_size,
					 uint32_t access, const char *bdf,
					 struct xnvme_be_upcie_cplane_registration *out)
{
	int err;

	pthread_mutex_lock(&g_register_lock);
	err = _xnvme_be_upcie_cplane_serve_register_mem(dmabuf_fd, nbytes, page_size, access, bdf,
							out);
	pthread_mutex_unlock(&g_register_lock);

	return err;
}

static void
_xnvme_be_upcie_cplane_serve_unregister_mem(struct xnvme_be_upcie_cplane_registration *reg)
{
	if (!reg) {
		return;
	}

	if (reg->file_map >= 0) {
		struct _cplane_file_map *map = &g_file_maps[reg->file_map];

		if (map->refs && !--map->refs) {
			int err = iommufd_ioas_unmap(&g_upcie_rte.aspace.iommufd, map->iova,
						     map->nbytes);

			if (err) {
				XNVME_DEBUG("FAILED: iommufd_ioas_unmap(); err(%d)", err);
			}
			xnvme_be_upcie_cplane_serve_buf_free(map->desc_offset);
		}
	} else if (reg->region >= 0) {
		struct _cplane_region *region = &g_regions[reg->region];

		if (region->refs && !--region->refs) {
			_region_term(region);
		} else if (region->refs) {
			_region_dev_put(region, reg->dev);
		}
		_imp_put();
	} else if (reg->desc_offset) {
		xnvme_be_upcie_cplane_serve_buf_free(reg->desc_offset);
	}
	if (reg->attached) {
		dmabuf_import_detach(&reg->dmabuf);
	}
	free(reg->desc);

	memset(reg, 0, sizeof(*reg));
	reg->map_fd = -1;
	reg->region = -1;
	reg->file_map = -1;
}

void
xnvme_be_upcie_cplane_serve_unregister_mem(struct xnvme_be_upcie_cplane_registration *reg)
{
	pthread_mutex_lock(&g_register_lock);
	_xnvme_be_upcie_cplane_serve_unregister_mem(reg);
	pthread_mutex_unlock(&g_register_lock);
}
#endif
