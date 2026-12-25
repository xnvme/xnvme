// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem constructor: wrap an existing hipmem_heap (LUT translator)
 * =================================================================
 *
 * Closes the "CPU-init + HIP VRAM + iommu=pt/off" cell of the grid by
 * borrowing an already-populated hipmem_heap. The heap has already
 * called hipMalloc for the device VA range,
 * hipMemGetHandleForAddressRange to export as a dma-buf,
 * dmabuf_import_attach + dmabuf_get_lut to enumerate per-device-page PAs into
 * heap->phys_lut. This constructor just points the LUT-translator
 * fields on struct dmamem at the already-populated table and marks the
 * dmamem as wrapping (owned=0) so destroy does not touch the heap's
 * lifetime.
 *
 * The heap's device VA is NOT CPU-mappable; dmem->cpu_va is left NULL,
 * and callers compose PRPs via dmamem_offset_to_iova() with offsets
 * measured from heap->vaddr.
 *
 * dmamem_from_hip_iommu_map_pa() covers the neighbouring cell, where an IOMMU
 * translates for the device. It reuses the backend below and differs only in
 * installing a mapping per allocation; see
 * <upcie/dmamem_iommu_map_pa.h>.
 *
 * @file dmamem_hip.h
 * @version 0.13.1
 */

/**
 * Granularity for a HIP-backed dmamem_registry.
 *
 * Deliberately not the device's alloc_granularity, which ROCm reports as 4096.
 * That number describes allocation, not physical layout: no run in a measured
 * export was shorter than 4 MiB, so 2 MiB windows never straddle a jump, while
 * sizing the LUT by 4096 would reserve 512 GiB of address space against 1 GiB
 * at 2 MiB. See `tools/upcie_dmabuf_probe_hip`.
 */
#define DMAMEM_HIP_REGISTRY_GRANULARITY (2UL << 20)

/**
 * Export the allocation at `va` and say where it starts in what was exported
 *
 * ROCm exports the buffer object an allocation lies in, and it packs
 * allocations below 2 MiB into a shared object one after the other, so the
 * dma-buf starts `offset_out` bytes before the allocation.
 *
 * @return 0 on success with the dma-buf in `fd_out`, negative errno on failure.
 */
static inline int
dmamem_hip_registry_export(struct hipmem_config *config, uint64_t va, size_t nbytes, int *fd_out,
			   uint64_t *offset_out)
{
	const size_t pagesize = (size_t)config->pagesize;
	/* The export needs a page-aligned length; a runtime-reported size need
	 * not be one. Rounding up stays inside the page-backed allocation. */
	const size_t export_nbytes = (nbytes + pagesize - 1) & ~(pagesize - 1);
	hsa_status_t status;

	status = hsa_amd_portable_export_dmabuf((void *)(uintptr_t)va, export_nbytes, fd_out,
						offset_out);
	if (status != HSA_STATUS_SUCCESS) {
		UPCIE_DEBUG("FAILED: hsa_amd_portable_export_dmabuf(0x%" PRIx64
			    ", %zu), status: %d",
			    va, export_nbytes, (int)status);
		return -EIO;
	}

	return 0;
}

/**
 * Recover the buffer object that `va` falls inside, for a dmamem_registry.
 *
 * An export describes a buffer object, not a range, so a registration has to be
 * placed at its offset within one. The allocation the runtime reports is not
 * that object: of the allocations packed into a shared object, only the first
 * starts where the dma-buf does. Exporting the allocation gives the object and
 * where the allocation starts in it.
 *
 * @return 0 on success, -EINVAL when `va` is not a known device address.
 */
static inline int
dmamem_hip_registry_range(void *ctx, uint64_t va, uint64_t *base_out, size_t *size_out)
{
	struct hipmem_config *config = ctx;
	uint64_t offset              = 0;
	size_t nbytes                = 0;
	off_t object_nbytes;
	int dmabuf_fd = -1;
	void *b       = NULL;
	hipError_t cr;
	int err;

	cr = hipMemGetAddressRange((hipDeviceptr_t *)&b, &nbytes, (hipDeviceptr_t)va);
	if (cr != hipSuccess) {
		UPCIE_DEBUG("FAILED: hipMemGetAddressRange(0x%" PRIx64 "), cr: %d", va, cr);
		return -EINVAL;
	}

	err = dmamem_hip_registry_export(config, (uint64_t)b, nbytes, &dmabuf_fd, &offset);
	if (err) {
		return err;
	}
	object_nbytes = lseek(dmabuf_fd, 0, SEEK_END);
	close(dmabuf_fd);
	if ((object_nbytes < 0) || ((offset + nbytes) > (uint64_t)object_nbytes)) {
		UPCIE_DEBUG("FAILED: allocation(0x%" PRIx64 ", %zu) at offset(%" PRIu64
			    ") is not inside its dma-buf",
			    (uint64_t)b, nbytes, offset);
		return -EIO;
	}

	*base_out = (uint64_t)b - offset;
	*size_out = (size_t)object_nbytes;

	return 0;
}

/**
 * Make one buffer object addressable, for a dmamem_registry.
 *
 * Exports the object as a dma-buf once, attaches it, and summarises the scatter
 * list into one address per granule. Why the object rather than the registered
 * range is in dmamem_registry.h, under Backings. The export goes through the
 * allocation that `va` lies in, since the start of an object need not be
 * allocated.
 *
 * @return 0 on success, negative errno on failure. -EOPNOTSUPP when a granule
 *         turns out not to be contiguous.
 */
static inline int
dmamem_hip_registry_populate(void *ctx, uint64_t va, uint64_t base, size_t UPCIE_UNUSED(size),
			     uint64_t granularity, uint64_t *lut_out, size_t nlut,
			     struct dmabuf *attach_out)
{
	struct hipmem_config *config = ctx;
	struct dmabuf attach         = {0};
	uint64_t offset              = 0;
	size_t nbytes                = 0;
	int dmabuf_fd                = -1;
	void *b                      = NULL;
	hipError_t cr;
	int err;

	cr = hipMemGetAddressRange((hipDeviceptr_t *)&b, &nbytes, (hipDeviceptr_t)va);
	if (cr != hipSuccess) {
		UPCIE_DEBUG("FAILED: hipMemGetAddressRange(0x%" PRIx64 "), cr: %d", va, cr);
		return -EINVAL;
	}

	err = dmamem_hip_registry_export(config, (uint64_t)b, nbytes, &dmabuf_fd, &offset);
	if (err) {
		return err;
	}
	if (((uint64_t)b - offset) != base) {
		UPCIE_DEBUG("FAILED: base(0x%" PRIx64 ") is not the object of 0x%" PRIx64, base,
			    va);
		close(dmabuf_fd);
		return -EINVAL;
	}

	/* NOTE: EXPERIMENTAL dependency, see <upcie/experimental/dmabuf_import.h> */
	err = dmabuf_import_attach(dmabuf_fd, &attach);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_import_attach(), err: %d", err);
		close(dmabuf_fd);
		return err;
	}

	err = dmabuf_get_granule_lut(&attach, lut_out, nlut, granularity);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_get_granule_lut(), err: %d", err);
		dmabuf_import_detach(&attach);
		return err;
	}

	*attach_out = attach;

	return 0;
}

/**
 * Release one allocation made addressable by dmamem_hip_registry_populate().
 */
static inline void
dmamem_hip_registry_release(void *UPCIE_UNUSED(ctx), struct dmabuf *attach)
{
	dmabuf_import_detach(attach);
}

/**
 * Build a dmamem for a HIP heap that a device reaches through an IOMMU
 *
 * The registry constructor yields physical addresses, which a device behind an
 * IOMMU cannot use; this maps the exported heap into the IOAS instead. Current
 * kernels refuse GPU dma-bufs in IOMMU_IOAS_MAP_FILE, so this returns -ENOTSUP
 * until they accept them.
 *
 * @param dmem Pre-allocated dmamem to fill
 * @param heap A HIP heap from hipmem_heap_init
 * @param iommufd The address space the device is attached to
 *
 * @return 0 on success, negative errno on failure
 */
static inline int
dmamem_from_hip_iommufd(struct dmamem *dmem, struct hipmem_heap *heap, struct iommufd *iommufd)
{
	int dmabuf_fd = -1;
	hipError_t cr;
	int err;

	if (!dmem || !heap || !iommufd) {
		return -EINVAL;
	}

	cr = hipMemGetHandleForAddressRange(&dmabuf_fd, (hipDeviceptr_t)heap->vaddr, heap->size,
					    hipMemRangeHandleTypeDmaBufFd, 0);
	if (cr != hipSuccess) {
		UPCIE_DEBUG("FAILED: hipMemGetHandleForAddressRange(); hipError_t(%d)", cr);
		return -EIO;
	}

	err = dmamem_from_dmabuf(dmem, iommufd, dmabuf_fd, heap->size);
	if (err) {
		close(dmabuf_fd);
		UPCIE_DEBUG("FAILED: dmamem_from_dmabuf(hip heap); err(%d)", err);
		return err;
	}

	dmem->backing = DMAMEM_BACKING_DMABUF;
	dmem->base_va = (void *)(uintptr_t)heap->vaddr;

	return 0;
}

/**
 * Build a registry-translating dmamem around a hipmem_heap.
 *
 * The dmamem owns the registry: it is initialised here, seeded with the heap,
 * and torn down by dmamem_destroy(). The heap is adopted rather than
 * rediscovered, since it enumerated its own addresses at init, and it then
 * resolves through the same translator as every buffer handed over with
 * dmamem_register(). That is what lets one dmamem serve both, so the command
 * paths need no notion of where a buffer came from.
 *
 * The heap is borrowed and must outlive the dmamem.
 *
 * `va_bits` bounds the LUT reservation to that much address space; 0 selects
 * the default, which covers the 47-bit user range. Lower it where the
 * reservation is not affordable, under `ulimit -v` or `vm.overcommit_memory=2`,
 * bearing in mind that a region mapped above the bound cannot be registered.
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
dmamem_from_hip_registry(struct dmamem *dmem, struct hipmem_heap *heap, int va_bits)
{
	int err;

	if (!dmem || !heap || !heap->phys_lut || !heap->config) {
		return -EINVAL;
	}

	memset(dmem, 0, sizeof(*dmem));

	err = dmamem_registry_init(&dmem->registry, DMAMEM_HIP_REGISTRY_GRANULARITY, va_bits,
				   dmamem_hip_registry_range, dmamem_hip_registry_populate,
				   dmamem_hip_registry_release, heap->config);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_registry_init(), err: %d", err);
		return err;
	}

	err = dmamem_registry_adopt(&dmem->registry, (void *)(uintptr_t)heap->vaddr, heap->size,
				    heap->phys_lut, heap->config->device_pagesize_shift, NULL);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_registry_adopt(heap), err: %d", err);
		dmamem_registry_term(&dmem->registry);
		return err;
	}

	dmem->fd         = -1;
	dmem->base_va    = (void *)(uintptr_t)heap->vaddr;
	dmem->cpu_va     = NULL;
	dmem->size       = heap->size;
	dmem->backing    = DMAMEM_BACKING_DMABUF;
	dmem->translator = DMAMEM_XLATE_LUT;
	dmem->owned      = 0;

	return 0;
}

/**
 * Build a registry-translating dmamem around a hipmem_heap, addressed through
 * an enforcing IOMMU.
 *
 * The HIP counterpart to dmamem_from_cuda_iommu_map_pa(); see that function.
 *
 * `imp` is borrowed and must be closed only after dmamem_destroy().
 *
 * @param dmem    Pre-allocated dmamem descriptor to fill
 * @param heap    Borrowed hipmem_heap; must outlive the dmamem
 * @param va_bits Bounds the LUT reservation; 0 selects the default
 * @param imp     Open iommu-map-pa handle naming the target device
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
dmamem_from_hip_iommu_map_pa(struct dmamem *dmem, struct hipmem_heap *heap, int va_bits,
			     struct dmamem_iommu_map_pa *imp)
{
	int err;

	if (!dmem || !heap || !heap->config || !imp) {
		return -EINVAL;
	}

	err = dmamem_from_iommu_map_pa(dmem, imp, DMAMEM_HIP_REGISTRY_GRANULARITY, va_bits,
				       dmamem_hip_registry_range, dmamem_hip_registry_populate,
				       dmamem_hip_registry_release, heap->config);
	if (err) {
		return err;
	}

	dmem->base_va = (void *)(uintptr_t)heap->vaddr;
	dmem->size    = heap->size;
	dmem->backing = DMAMEM_BACKING_DMABUF;

	err = dmamem_register(dmem, (void *)(uintptr_t)heap->vaddr, heap->size);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_register(heap), err: %d", err);
		dmamem_destroy(dmem);
		return err;
	}

	return 0;
}
