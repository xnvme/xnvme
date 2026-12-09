// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_MEM_H
#define __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_MEM_H
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>

#define XNVME_BE_UPCIE_CPLANE_REGIONS_MAX 256

/**
 * Allocate `nbytes` from the heap on a client's behalf, reporting its heap offset
 *
 * Below 2 MiB it comes from a granule of client payloads, apart from queue memory.
 *
 * @param align A power of two the offset is a multiple of; 0 for 64 bytes
 * @param alloc_nbytes Set to what the allocation took, where not NULL
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_buf_alloc(size_t nbytes, size_t align, uint64_t *offset,
				      uint64_t *alloc_nbytes);

/**
 * Free a heap allocation made by xnvme_be_upcie_cplane_serve_buf_alloc()
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_buf_free(uint64_t offset);

struct xnvme_be_upcie_cplane_registration {
	uint64_t desc_offset;
	struct dmabuf dmabuf;
	int attached;
	int map_fd; ///< -1 where the mode needs none
	uint64_t map_handle;
	int region;   ///< -1 when there is none
	int dev;      ///< The device of the range it was made through
	int file_map; ///< -1 when IOMMU_IOAS_MAP_FILE did not map it

	/** The server's copy of the description; clients can write the one in the heap */
	struct hostmem_shared_desc *desc;
};

/**
 * Register a dma-buf for the devices to reach
 *
 * @param access UPCIE_IPC_DMA_MAP_FLAG_READ and UPCIE_IPC_DMA_MAP_FLAG_WRITE, the access the
 *               devices get where an IOMMU translates; at least one of them
 *
 * @return 0 on success, -EINVAL for an access of neither or of other bits, negative errno on
 *         error
 */
int
xnvme_be_upcie_cplane_serve_register_mem(int dmabuf_fd, uint64_t nbytes, uint32_t page_size,
					 uint32_t access, const char *bdf,
					 struct xnvme_be_upcie_cplane_registration *out);

/** Idempotent: `reg` is reset to hold nothing */
void
xnvme_be_upcie_cplane_serve_unregister_mem(struct xnvme_be_upcie_cplane_registration *reg);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_MEM_H */
