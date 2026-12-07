// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Mapping memory into the IOMMU address space a controller is opened in
 *
 * @file nvme_iommu.h
 */

#ifndef __UPCIE_NVME_IOMMU_H
#define __UPCIE_NVME_IOMMU_H

/**
 * The kind of IOMMU address space
 */
enum nvme_iommu_kind {
	NVME_IOMMU_NONE    = 0, ///< There is none
	NVME_IOMMU_IOMMUFD = 1, ///< An iommufd, with the IOAS named
	NVME_IOMMU_TYPE1   = 2, ///< A vfio type1 container
};

/**
 * An IOMMU address space
 */
struct nvme_iommu_handle {
	int fd;           ///< The iommufd or the type1 container
	uint32_t ioas_id; ///< The IOAS, with NVME_IOMMU_IOMMUFD
	uint8_t kind;     ///< An enum nvme_iommu_kind
};

/**
 * Map memory of the caller's own at `iova`, in the address space of `iommu`
 *
 * The pages are pinned and counted against the caller's RLIMIT_MEMLOCK. The
 * IOVA must lie inside the IOMMU's aperture and outside its reserved ranges.
 *
 * @param iommu The address space
 * @param va Page-aligned start of the memory
 * @param nbytes Page-aligned length
 * @param iova Where the device reaches it
 *
 * @return 0 on success, -EEXIST when any of the range is taken, other negative
 *         errno on failure
 */
static inline int
nvme_iommu_map(const struct nvme_iommu_handle *iommu, void *va, size_t nbytes, uint64_t iova)
{
	if (iommu->kind == NVME_IOMMU_TYPE1) {
		struct vfio_container container     = {.fd = iommu->fd};
		struct vfio_iommu_type1_dma_map map = {.argsz = sizeof(map)};

		map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
		map.vaddr = (uint64_t)va;
		map.iova  = iova;
		map.size  = nbytes;

		return vfio_iommu_map_dma(&container, &map) ? -errno : 0;
	}
	if (iommu->kind == NVME_IOMMU_IOMMUFD) {
		struct iommufd ctx = {.fd = iommu->fd, .ioas_id = iommu->ioas_id};

		return iommufd_ioas_map(&ctx, (uint64_t)va, nbytes,
					IOMMU_IOAS_MAP_FIXED_IOVA | IOMMU_IOAS_MAP_READABLE |
						IOMMU_IOAS_MAP_WRITEABLE,
					&iova);
	}

	return -EINVAL;
}

/**
 * Remove a mapping made by nvme_iommu_map()
 *
 * @return 0 on success, -ENOENT when nothing was mapped in the range, other negative
 *         errno on failure
 */
static inline int
nvme_iommu_unmap(const struct nvme_iommu_handle *iommu, uint64_t iova, size_t nbytes)
{
	if (iommu->kind == NVME_IOMMU_TYPE1) {
		struct vfio_container container         = {.fd = iommu->fd};
		struct vfio_iommu_type1_dma_unmap unmap = {.argsz = sizeof(unmap)};

		unmap.iova = iova;
		unmap.size = nbytes;

		if (vfio_iommu_unmap_dma(&container, &unmap)) {
			return -errno;
		}

		return unmap.size ? 0 : -ENOENT;
	}
	if (iommu->kind == NVME_IOMMU_IOMMUFD) {
		struct iommufd ctx = {.fd = iommu->fd, .ioas_id = iommu->ioas_id};

		return iommufd_ioas_unmap(&ctx, iova, nbytes);
	}

	return -EINVAL;
}

#endif /* __UPCIE_NVME_IOMMU_H */
