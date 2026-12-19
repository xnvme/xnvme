// SPDX-License-Identifier: BSD-3-Clause

/**
 * Heap-based memory allocator backed by the HIP/ROCm runtime
 * ==========================================================
 *
 * This heap implementation uses the HIP/ROCm runtime to pre-allocate memory and
 * the dma-buf interface to get the physical addresses.
 *
 * EXPERIMENTAL dependency: the physical addresses come from the out-of-tree
 * dmabuf-import DKMS module, see <upcie/experimental/dmabuf_import.h>.
 *
 * While the heap memory is allocated on the GPU, the freelist is maintained in
 * host memory. This avoids segfaults at the cost of slower alloc/free.
 *
 * Caveat: Hardware requirements
 * -----------------------------
 * This requires a GPU with support for PCIe P2P DMA and a large BAR1 memory
 * region. To find the size of the BAR1 memory run:
 *
 *	rocm-smi --showmeminfo vram
 *
 *
 * @file hipmem_heap.h
 * @version 0.13.1
 */

/**
 * A block in the freelist
 *
 * Each block represents a memory segment which can either be free or allocated.
 * The blocks are produced by hipmem_heap_block_alloc() or
 * hipmem_heap_block_alloc_aligned().
 */
struct hipmem_heap_block {
	uint64_t vaddr; ///< Virtual address of the underlying memory segment (stored as integer to
			///< avoid segfaults)
	size_t size;    ///< Size of the underlying memory segment
	int free;       ///< If free == 1, the block is free and can be allocated
	struct hipmem_heap_block *next; ///< Pointer to the next element in the freelist
};

/**
 * A pre-allocated heap providing memory for a buffer-allocator
 */
struct hipmem_heap {
	uint64_t vaddr; ///< Virtual address of the beginning of the heap (stored as integer to
			///< avoid segfaults)
	struct hipmem_heap_block *freelist; ///< Pointers to description of free memory in the heap
	struct dmabuf dmabuf;               ///< Representation of a dma-buf
	struct hipmem_config *config;       ///< Device memory configuration (page sizes)
	size_t size;                        ///< Size of the heap
	size_t nphys; ///< Number of device pages backing 'memory' (size / config->device_pagesize)
	uint64_t *
		phys_lut; ///< An array of physical addresses; one for each device page in 'memory'
};

/**
 * Print information about the given heap and each block in its freelist
 */
static inline int
hipmem_heap_pp(struct hipmem_heap *heap)
{
	int wrtn = 0;

	wrtn += printf("hipmem_heap:");

	if (!heap) {
		wrtn += printf(" ~\n");
		return 0;
	}

	wrtn += printf("\n");

	wrtn += printf("  size: '%zu'\n", heap->size);
	wrtn += printf("  pagesize: '%d'\n", heap->config->pagesize);
	wrtn += printf("  device_pagesize: '%d'\n", heap->config->device_pagesize);
	wrtn += printf("  nphys: '%zu'\n", heap->nphys);
	wrtn += printf("  phys:\n");
	for (size_t i = 0; i < heap->nphys; ++i) {
		wrtn += printf("  - 0x%" PRIx64 "\n", heap->phys_lut[i]);
	}

	wrtn += printf("  freelist:\n");
	for (struct hipmem_heap_block *block = heap->freelist; block; block = block->next) {
		wrtn += printf("  - {vaddr: 0x%" PRIx64 ", size: %zu, free: %d}\n", block->vaddr,
			       block->size, block->free);
	}

	return wrtn;
}

/**
 * Free every block in the freelist
 */
static inline void
hipmem_heap_empty_freelist(struct hipmem_heap_block *block)
{
	struct hipmem_heap_block *next;

	while (block) {
		next = block->next;
		free(block);
		block = next;
	}
}

/**
 * Terminate the given heap, freeing the underlying memory and emptying the freelist
 */
static inline void
hipmem_heap_term(struct hipmem_heap *heap)
{
	if (!heap) {
		return;
	}

	dmabuf_import_detach(&heap->dmabuf);
	hipmem_heap_empty_freelist(heap->freelist);
	free(heap->phys_lut);
	hipFree((void *)heap->vaddr);
}

/**
 * Initialize the given heap
 *
 * - Pre-allocate a va-space of 'size' bytes backend by GPU page(s)
 * - Setup the LUT / physical address for the va-space
 *
 * NOTE: The HIP runtime auto-initializes on first use, so no explicit
 * driver/context setup is required before calling this function.
 *
 * NOTE: 'config' must remain valid for the lifetime of 'heap'.
 *
 */
static inline int
hipmem_heap_init(struct hipmem_heap *heap, size_t size, struct hipmem_config *config)
{
	void *vaddr;
	int dmabuf_fd = -1, err;

	if (!heap || !config) {
		return -EINVAL;
	}

	// AMD's dma-buf export (hipMemGetHandleForAddressRange) needs the range
	// 2 MiB-aligned, coarser than the 4 KiB alloc_granularity, so round the heap
	// size up to 2 MiB; a sub-2-MiB-aligned size is rejected downstream.
	size = (size + (2 * 1024 * 1024ULL) - 1) & ~((2 * 1024 * 1024ULL) - 1);

	memset(heap, 0, sizeof(*heap));
	heap->config = config;

	err = hipMalloc(&vaddr, size);
	if (err) {
		UPCIE_DEBUG("FAILED: hipMalloc(heap), err: %d", err);
		return err;
	}

	// flags=0: ROCm 7.1 rejects the explicit hipMemRangeFlagDmaBufMappingTypePcie,
	// and BAR-backed VRAM exports P2P-able without it.
	err = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)vaddr, size,
					     hipMemRangeHandleTypeDmaBufFd, 0);
	if (err) {
		UPCIE_DEBUG("FAILED: hipMemGetHandleForAddressRange(heap), err: %d", err);
		goto error;
	}

	heap->vaddr = (uint64_t)vaddr;
	heap->size  = size;

	// Initialize a single free block spanning the entire heap
	heap->freelist = malloc(sizeof(struct hipmem_heap_block));
	if (!heap->freelist) {
		err = -errno;
		UPCIE_DEBUG("FAILED: malloc(freelist), errno: %d", err);
		goto error;
	}

	heap->freelist->vaddr = heap->vaddr;
	heap->freelist->size  = heap->size;
	heap->freelist->free  = 1;
	heap->freelist->next  = NULL;

	/* NOTE: EXPERIMENTAL dependency, see <upcie/experimental/dmabuf_import.h> */
	err = dmabuf_import_attach(dmabuf_fd, &heap->dmabuf);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_import_attach(), err: %d", err);
		goto error;
	}

	// Setup the LUT at device page granularity, matching the dma-buf page size
	heap->nphys    = heap->size / heap->config->device_pagesize;
	heap->phys_lut = calloc(heap->nphys, sizeof(uint64_t));
	if (!heap->phys_lut) {
		err = -errno;
		UPCIE_DEBUG("FAILED: calloc(phys_lut), errno: %d", err);
		goto error_after_attach;
	}

	err = dmabuf_get_lut(&heap->dmabuf, heap->nphys, heap->phys_lut,
			     heap->config->device_pagesize);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_get_lut(), err: %d", err);
		goto error_after_attach;
	}

	return 0;

error_after_attach:
	dmabuf_import_detach(&heap->dmabuf);
	free(heap->freelist);
	free(heap->phys_lut);
	hipFree(vaddr);
	return err;
error:
	free(heap->freelist);
	free(heap->phys_lut);
	if (dmabuf_fd >= 0) {
		close(dmabuf_fd);
	}
	hipFree(vaddr);
	return err;
}

/**
 * Free a block allocated on the given heap
 *
 * Only blocks allocated by hipmem_heap_block_alloc(), hipmem_heap_block_alloc_aligned(),
 * hipmem_heap_block_alloc_array(), or hipmem_heap_block_alloc_array_aligned() can be freed.
 */
static inline void
hipmem_heap_block_free(struct hipmem_heap *heap, void *ptr)
{
	struct hipmem_heap_block *block;
	struct hipmem_heap_block *tmp;
	uint64_t vaddr;

	if (!ptr) {
		return;
	}

	vaddr = (uint64_t)ptr;
	block = heap->freelist;

	while (block && block->next) {
		if (block->vaddr == vaddr) {
			block->free = 1;
		} else if (block->next->vaddr == vaddr) {
			block->next->free = 1;
		}
		if (block->free && block->next->free) {
			tmp = block->next;
			block->size += tmp->size;
			block->next = tmp->next;
			free(tmp);
		} else {
			block = block->next;
		}
	}

	// The loop terminates when block->next is NULL, which means the last
	// block is never visited via the block->next->vaddr path. Handle it
	// explicitly so that freeing the final (or only) block in the freelist
	// is not silently dropped.
	if (block && block->vaddr == vaddr) {
		block->free = 1;
	}
}

/**
 * Allocate an array of elements on the given heap with a custom alignment
 *
 * Elements are guaranteed not to straddle device page boundaries, matching
 * the hugepage-boundary guarantee in hostmem_heap_block_alloc_array_aligned().
 *
 * NOTE: Unlike hostmem, the freelist metadata is stored in host memory (not
 * inside the GPU heap) because GPU virtual addresses cannot be dereferenced
 * from the CPU.
 */
static inline void *
hipmem_heap_block_alloc_array_aligned(struct hipmem_heap *heap, size_t elem_count,
				      size_t elem_size, size_t alignment)
{
	struct hipmem_heap_block *block = heap->freelist;
	size_t total_size;

	if (elem_count > SIZE_MAX / elem_size) {
		UPCIE_DEBUG("FAILED: Cannot allocate memory; elem_size(%zu) * elem_count(%zu) too "
			    "large",
			    elem_size, elem_count);
		errno = EINVAL;
		return NULL;
	}

	total_size = elem_count * elem_size;

	if (elem_size > (size_t)heap->config->device_pagesize ||
	    (total_size > (size_t)heap->config->device_pagesize &&
	     (size_t)heap->config->device_pagesize % elem_size != 0)) {
		UPCIE_DEBUG("FAILED: Cannot allocate memory; elem_size(%zu) must fit within "
			    "device page size(%d)",
			    elem_size, heap->config->device_pagesize);
		errno = ENOMEM;
		return NULL;
	}

	total_size = (total_size + alignment - 1) & ~(alignment - 1);

	while (block) {
		if (block->free && block->size >= total_size) {
			size_t offset, in_dpage_offset, dpage_remaining, disalignment, remaining;

			offset          = block->vaddr - heap->vaddr;
			in_dpage_offset = offset % heap->config->device_pagesize;
			dpage_remaining = heap->config->device_pagesize - in_dpage_offset;
			disalignment    = dpage_remaining % elem_size;

			if (dpage_remaining < total_size && disalignment) {
				// Not enough room in device page and allocating here would
				// straddle the device page boundary — insert a skip block to force
				// alignment
				struct hipmem_heap_block *newblock =
					malloc(sizeof(struct hipmem_heap_block));
				if (!newblock) {
					UPCIE_DEBUG("FAILED: malloc(newblock), errno: %d", errno);
					return NULL;
				}

				newblock->vaddr = block->vaddr + disalignment;
				newblock->size  = block->size - disalignment;
				newblock->free  = 1;
				newblock->next  = block->next;

				block->next = newblock;
				block->size = disalignment;

				block = block->next;
				continue;
			}

			remaining = block->size - total_size;
			if (remaining) {
				struct hipmem_heap_block *newblock =
					malloc(sizeof(struct hipmem_heap_block));
				if (!newblock) {
					UPCIE_DEBUG("FAILED: malloc(newblock), errno: %d", errno);
					return NULL;
				}

				newblock->vaddr = block->vaddr + total_size;
				newblock->size  = remaining;
				newblock->free  = 1;
				newblock->next  = block->next;

				block->next = newblock;
				block->size = total_size;
			}

			block->free = 0;
			return (void *)block->vaddr;
		}

		block = block->next;
	}

	errno = ENOMEM;
	return NULL;
}

/**
 * Allocate an array of elements on the given heap aligned to the host page size
 */
static inline void *
hipmem_heap_block_alloc_array(struct hipmem_heap *heap, size_t elem_count, size_t elem_size)
{
	return hipmem_heap_block_alloc_array_aligned(heap, elem_count, elem_size,
						     heap->config->pagesize);
}

/**
 * Allocate a block on the given heap with a custom alignment
 */
static inline void *
hipmem_heap_block_alloc_aligned(struct hipmem_heap *heap, size_t size, size_t alignment)
{
	size_t total_size, elem_count, elem_size;

	total_size = (size + heap->config->pagesize - 1) & ~(heap->config->pagesize - 1);
	elem_count = total_size / heap->config->pagesize;
	elem_size  = heap->config->pagesize;

	return hipmem_heap_block_alloc_array_aligned(heap, elem_count, elem_size, alignment);
}

/**
 * Allocate a block on the given heap aligned to the host page size (4KB)
 */
static inline void *
hipmem_heap_block_alloc(struct hipmem_heap *heap, size_t size)
{
	return hipmem_heap_block_alloc_aligned(heap, size, heap->config->pagesize);
}

/**
 * Test whether a virtual address falls inside the given heap's range.
 *
 * @return 1 if `virt` is inside the heap, 0 otherwise.
 */
static inline int
hipmem_heap_contains(struct hipmem_heap *heap, void *virt)
{
	uint64_t vaddr = (uint64_t)virt;

	return heap && vaddr >= heap->vaddr && vaddr < heap->vaddr + heap->size;
}

/**
 * Calculate the physical address of a block on the given heap
 */
static inline int
hipmem_heap_block_virt_to_phys(struct hipmem_heap *heap, void *virt, uint64_t *phys)
{
	size_t offset, page_idx, in_page_offset;
	uint64_t vaddr = (uint64_t)virt;

	if (!heap || !heap->phys_lut || !virt || !phys) {
		return -EINVAL;
	}

	if (vaddr < heap->vaddr || vaddr >= heap->vaddr + heap->size) {
		return -EINVAL;
	}

	// Compute byte offset from base of heap
	offset = vaddr - heap->vaddr;

	// Determine which page this address falls into
	page_idx = offset / heap->config->device_pagesize;

	if (page_idx >= heap->nphys) {
		return -EINVAL;
	}

	// Offset within that page
	in_page_offset = offset % heap->config->device_pagesize;

	*phys = heap->phys_lut[page_idx] + in_page_offset;

	return 0;
}

/**
 * Calculate the physical address of a block on the given heap
 *
 * Same as hipmem_buffer_virt_to_phys() but without any error-handling, thus return the phys
 * address instead of error
 */
static inline uint64_t
hipmem_heap_block_vtp(struct hipmem_heap *heap, void *virt)
{
	size_t offset, page_idx, in_page_offset;
	uint64_t vaddr = (uint64_t)virt;

	// Compute byte offset from base of heap
	offset = vaddr - heap->vaddr;

	// Determine which page this address falls into
	page_idx = offset >> heap->config->device_pagesize_shift;
	assert(page_idx < heap->nphys);

	// Offset within that page
	in_page_offset = offset & (heap->config->device_pagesize - 1);

	return heap->phys_lut[page_idx] + in_page_offset;
}
