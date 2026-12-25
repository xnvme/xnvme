/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * @file libxnvme_buf.h
 */

/**
 * Allocate a buffer for IO with the given device
 *
 * The buffer will be aligned to device geometry and DMA allocated if required by the backend for
 * command payloads
 *
 * @note nbytes must be greater than zero and a multiple of minimal granularity
 * @note De-allocate the buffer using xnvme_buf_free()
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param nbytes The size of the allocated buffer in bytes
 *
 * @return On success, a pointer to the allocated memory is returned. On error, NULL is returned
 * and `errno` set to indicate the error.
 *
 * @nullable return
 */
void *
xnvme_buf_alloc(const struct xnvme_dev *dev, size_t nbytes);

/**
 * Reallocate a buffer for IO with the given device
 *
 * The buffer will be aligned to device geometry and DMA allocated if required by the backend for
 * IO
 *
 * @note nbytes must be greater than zero and a multiple of minimal granularity
 * @note De-allocate the buffer using xnvme_buf_free()
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param buf The buffer to reallocate
 * @param nbytes The size of the allocated buffer in bytes
 *
 * @return On success, a pointer to the allocated memory is returned. On error, NULL is returned
 * and `errno` set to indicate the error.
 *
 * @nullable return
 */
void *
xnvme_buf_realloc(const struct xnvme_dev *dev, void *buf, size_t nbytes);

/**
 * Free the given IO buffer allocated with xnvme_buf_alloc()
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param buf Pointer to a buffer allocated with xnvme_buf_alloc()
 */
void
xnvme_buf_free(const struct xnvme_dev *dev, void *buf);

/**
 * Allocate a buffer of physical memory, aligned for IO with the given device
 *
 * @note nbytes must be greater than zero and a multiple of minimal granularity
 * @note De-allocate the buffer using xnvme_buf_phys_free()
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param nbytes The size of the allocated buffer in bytes
 * @param[out] phys A pointer to the variable to hold the physical address of the allocated
 * buffer. If NULL, the physical address is not returned.
 *
 * @return On success, a pointer to the allocated memory is returned. On error, NULL is returned
 * and `errno` set to indicate the error.
 *
 * @nullable return phys
 */
void *
xnvme_buf_phys_alloc(const struct xnvme_dev *dev, size_t nbytes, uint64_t *phys);

/**
 * Free the given buffer of physical memory allocated with xnvme_buf_phys_alloc()
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param buf Pointer to a buffer allocated with xnvme_buf_phys_alloc()
 */
void
xnvme_buf_phys_free(const struct xnvme_dev *dev, void *buf);

/**
 * Re-allocate a buffer of physical memory, aligned for IO with the given device
 *
 * @note nbytes must be greater than zero and a multiple of minimal granularity
 * @note De-allocate the buffer using xnvme_buf_phys_free()
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param buf The buffer to reallocate
 * @param nbytes The size of the allocated buffer in bytes
 * @param[out] phys A pointer to the variable to hold the physical address of the allocated
 * buffer. If NULL, the physical address is not returned.
 *
 * @return On success, a pointer to the allocated memory is returned. On error, NULL is returned
 * and `errno` set to indicate the error.
 *
 * @nullable return phys
 */
void *
xnvme_buf_phys_realloc(const struct xnvme_dev *dev, void *buf, size_t nbytes, uint64_t *phys);

/**
 * Retrieve the address by which the device reaches the given buffer
 *
 * The buffer lies in an allocation of xnvme_buf_phys_alloc() or xnvme_buf_alloc(), or in memory
 * registered with xnvme_buf_register() or xnvme_buf_register_dmabuf(). The address is an I/O
 * virtual address where an IOMMU translates for the device, and a physical address otherwise.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param buf Pointer into the allocation or registered memory
 * @param[out] phys A pointer to the variable to hold the address
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_vtophys(const struct xnvme_dev *dev, void *buf, uint64_t *phys);

/**
 * Register memory the caller allocated for use as command payload with the given device
 *
 * Registering makes memory that the caller did not allocate with xnvme_buf_alloc() usable as the
 * payload of commands to the device. Which memory a backend accepts, host memory or CUDA or HIP
 * memory, and what registering does differ per backend; the section "Registering memory" of the
 * documentation lists both. With SPDK, a registration belongs to the process and applies to every
 * device. A backend may register more than the given range: io_uring_dmabuf registers the whole
 * CUDA or HIP allocation that holds vaddr, so registering another part of that allocation
 * increments the reference count of the same registration.
 *
 * Call xnvme_buf_unregister() once for each successful call of this function. Where a backend
 * registers memory, registering a range that is registered already, or a range within one,
 * increments the reference count of that registration, and registering a range that otherwise
 * overlaps a registration returns `-EBUSY`. On upcie and io_uring_dmabuf, registering host memory
 * that overlaps a dma-buf registered with xnvme_buf_register_dmabuf() returns `-EBUSY`. Memory
 * from xnvme_buf_alloc() is usable already, and registering and unregistering it does nothing.
 *
 * @note Unregister the memory with xnvme_buf_unregister()
 * @note vaddr and nbytes must be multiples of the alignment given by xnvme_buf_get_alignment()
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param vaddr The address of the memory; for CUDA or HIP memory, the device pointer
 * @param nbytes The number of bytes to register, starting at vaddr
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_register(const struct xnvme_dev *dev, void *vaddr, size_t nbytes);

/**
 * Register a dma-buf for use as command payload with the given device, described by 'mem'
 *
 * The caller fills 'mem' as ::xnvme_mem_info describes memory: 'dmabuf_fd' is the dma-buf,
 * 'va' the address the caller chooses for its first byte, 'nbytes' its size, 'kind' what memory
 * it holds, ::XNVME_MEM_KIND_HOST or ::XNVME_MEM_KIND_DEVICE, and 'owner' for DEVICE the PCI
 * address of the device the memory lies on, or 0 when not known. A queue whose memory lies in the
 * dma-buf describes that memory with the same 'kind' and 'owner', so that a device given the
 * queue decides from the description whether it reaches the memory. The whole dma-buf is
 * registered: 'nbytes' is its size and 'dmabuf_offset' is 0, since registering a part of a dma-buf
 * is not supported. Where the exporter of the dma-buf exports one kind of memory only, a 'kind'
 * that is not that kind returns `-EINVAL`: udmabuf exports host memory, and vfio-pci exports the
 * memory of a device.
 *
 * A command with a payload address in the range transfers to or from the dma-buf at the offset of
 * the payload address from 'va'. A backend translates the payload address when building the
 * command. Neither registering nor building a command accesses the range with the CPU, so the
 * range need not be mapped, and may be mapped PROT_NONE or be GPU memory. While the dma-buf is
 * registered, keep other memory from being mapped in the range, for example by reserving the
 * range with mmap() and PROT_NONE, since a payload there transfers to or from the dma-buf. On
 * io_uring_dmabuf, only xnvme_cmd_pass() on a queue translates the payload address, for a payload
 * that lies within the range; the other commands return `-EINVAL` for a payload that overlaps
 * the range. On upcie, xnvme_cmd_pass_iov() returns `-EINVAL` for a vector whose elements are
 * neither all in registered dma-bufs nor all outside them.
 *
 * The caller may close 'dmabuf_fd' once this function returns. Registering the dma-buf again at
 * 'va', with the descriptor or a duplicate of it and the same 'kind' and 'owner', increments the
 * reference count of the registration, as xnvme_buf_register() does. To register the dma-buf with
 * another device, pass the descriptor or a duplicate of it. On upcie, upcie-cuda and upcie-hip, a
 * registered 'va' holds one dma-buf for the whole process, so registering another dma-buf at 'va',
 * also one of the same memory, returns `-EBUSY` through every device. On io_uring_dmabuf,
 * registering another dma-buf at 'va' with the same device returns `-EBUSY`.
 *
 * @note Unregister the dma-buf with xnvme_buf_unregister(), passing 'va'
 * @note 'va' and the size of the dma-buf must be multiples of 4096 on upcie, and of the GPU page
 * size on upcie-cuda and upcie-hip
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param mem The dma-buf and the memory it holds
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-ENOSYS` when the
 * device does not register dma-bufs; `-EINVAL` when 'dmabuf_fd' is not a dma-buf, 'nbytes' is not
 * its size, 'dmabuf_offset' or 'rsvd' is not zero, 'kind' is neither HOST nor DEVICE, HOST is
 * given an 'owner', the exporter contradicts 'kind', or a registration of the dma-buf at 'va' has
 * another 'kind' or 'owner'; and `-EBUSY` when 'va' lies inside a registered range, the dma-buf
 * partly overlaps one, the dma-buf overlaps registered host memory, or another dma-buf is
 * registered at 'va': through any device on upcie, upcie-cuda and upcie-hip, and with the same
 * device on io_uring_dmabuf.
 *
 * @errno
 */
int
xnvme_buf_register_dmabuf(const struct xnvme_dev *dev, const struct xnvme_mem_info *mem);

/**
 * Unregister memory registered with xnvme_buf_register() or xnvme_buf_register_dmabuf()
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param vaddr The address the memory was registered at
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_unregister(const struct xnvme_dev *dev, void *vaddr);

/**
 * Retrieve the alignment of memory to register with the given device
 *
 * The alignment is a power of two, and at least `sizeof(void *)`. It is the larger of what the
 * device needs to register memory, of any kind it takes, and what its I/O path needs of command
 * payloads. Retrieve it before allocating memory that is to be registered, to allocate it
 * suitably.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param align Set to the alignment on success
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned and `align` is left
 * untouched; `-ENOSYS` when the device does not register memory.
 *
 * @errno
 */
int
xnvme_buf_get_alignment(const struct xnvme_dev *dev, size_t *align);

/**
 * Whether a property of memory holds, as xnvme_buf_get_props() reports it
 *
 * @enum xnvme_buf_prop
 */
enum xnvme_buf_prop {
	XNVME_BUF_PROP_UNKNOWN = 0x0, ///< The platform does not report the property
	XNVME_BUF_PROP_NO      = 0x1, ///< The property does not hold
	XNVME_BUF_PROP_YES     = 0x2, ///< The property holds
};

/**
 * Properties of a range of memory, as xnvme_buf_get_props() reports them
 *
 * cpu_access is XNVME_BUF_PROP_YES when the process maps every byte of the range readable and
 * writable, and XNVME_BUF_PROP_NO when a load or store in the range faults, as in a range reserved
 * with PROT_NONE to name a dma-buf. page_nbytes is the smallest page size of the mappings that
 * cover the range, and 0 when the process does not map all of it. numa_node is the NUMA node of
 * the present pages of the range, and -1 when the CPU cannot access the range, no page is present,
 * the pages are on more than one node, or move_pages() fails, as under a seccomp filter.
 *
 * @struct xnvme_buf_props
 */
struct xnvme_buf_props {
	uint32_t cpu_access;  ///< See enum xnvme_buf_prop
	int32_t numa_node;    ///< -1 when not on one node, or not known
	uint64_t page_nbytes; ///< 0 when not mapped, or not known
	uint8_t _rsvd[48];    ///< Zero; for properties to come
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_buf_props) == 64, "Incorrect size")

/**
 * Retrieve the properties of a range of memory from how the process maps it
 *
 * The range need not be allocated by or registered with xNVMe. The call does not access the
 * memory and does not make its pages present. On platforms other than Linux, cpu_access is
 * XNVME_BUF_PROP_UNKNOWN, page_nbytes is 0 and numa_node is -1.
 *
 * @note The cost grows with the number of mappings of the process; do not call in the I/O path
 *
 * @param vaddr Start of the range
 * @param nbytes Length of the range
 * @param props Set to the properties of the range, on success
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-EINVAL` when props
 * is NULL, nbytes is 0, or the range runs past the end of the address space.
 */
int
xnvme_buf_get_props(const void *vaddr, size_t nbytes, struct xnvme_buf_props *props);

/**
 * Allocate a buffer of virtual memory of the given `alignment` and `nbytes`
 *
 * @note You must use xnvme_buf_virt_free() to de-allocate the buffer
 *
 * @param alignment The alignment in bytes
 * @param nbytes The size of the buffer in bytes
 *
 * @return On success, a pointer to the allocated memory is return. On error, NULL is returned and
 * `errno` set to indicate the error
 *
 * @nullable return
 */
void *
xnvme_buf_virt_alloc(size_t alignment, size_t nbytes);

/**
 * Free the given virtual memory buffer
 *
 * @param buf Pointer to a buffer allocated with xnvme_buf_virt_alloc()
 */
void
xnvme_buf_virt_free(void *buf);

/**
 * Fills `buf` with content `nbytes` of content
 *
 * The behaviour of this function changes according to the value of content.
 *
 * If content is a single character, the buffer will be filled with nbytes
 * repetitions of this character.
 * NOTE: Make sure the argument uses string notation, e.g., "!". Giving a pointer
 * to a char won't work.
 *
 * If content is a file name, the buffer will be filled with nbytes of the
 * content of this file.
 *
 * If content == "zero", the buffer will be filled with 0s
 * If content == "anum", the buffer will be filled with ASCII characters in order
 * If content == "rand-k", the buffer will be filled with ASCII characters
 * randomly sampled with `srand(time(NULL))`
 * If content == "rand-t", the buffer will be filled with ASCII characters
 * randomly sampled with `srand(0)`
 *
 * @note CUDA or HIP memory that a backend allocated with xnvme_buf_alloc() or registered is
 * reached through its runtime; any other memory is reached by the CPU
 *
 * @param buf Pointer to the buffer to fill
 * @param content A single character, name of a file, or special "zero", "anum", "rand-k", "rand-t"
 * @param nbytes Amount of bytes to fill in buf
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_fill(void *buf, size_t nbytes, const char *content);

/**
 * Write zeroes to the first 'nbytes' of 'buf'
 *
 * @note CUDA or HIP memory that a backend allocated with xnvme_buf_alloc() or registered is
 * reached through its runtime; any other memory is reached by the CPU
 *
 * @param buf Pointer to the buffer to fill with zeroes
 * @param nbytes Amount of bytes to fill with zeroes in buf
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_clear(void *buf, size_t nbytes);

/**
 * Copy 'nbytes' from 'src' to 'dst'
 *
 * @note CUDA or HIP memory that a backend allocated with xnvme_buf_alloc() or registered is
 * reached through its runtime; any other memory is reached by the CPU
 *
 * @param dst Pointer to the destination buffer
 * @param src Pointer to the source buffer
 * @param nbytes Amount of bytes to copy
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_memcpy(void *dst, const void *src, size_t nbytes);

/**
 * Compare two buffers and count the number of differing bytes.
 *
 * @note CUDA or HIP memory that a backend allocated with xnvme_buf_alloc() or registered is
 * reached through its runtime; any other memory is reached by the CPU
 *
 * @param expected Pointer to buffer containing the expected data
 * @param actual Pointer to buffer to compare against the expected data
 * @param nbytes Number of bytes to compare
 * @param diff Output pointer storing the number of differing bytes
 *
 * @return 0 on success, negative `errno` on error.
 *
 * @errno
 */
int
xnvme_buf_diff(const void *expected, const void *actual, size_t nbytes, size_t *diff);

/**
 * Write content of buffer into file
 *
 * - If file exists, then it is truncated / overwritten
 * - If file does NOT exist, then it is created
 * - When file is created, permissions are set to user WRITE + READ
 *
 * @param buf Pointer to the buffer
 * @param nbytes Size of buf
 * @param path Destination where buffer will be dumped to
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_to_file(void *buf, size_t nbytes, const char *path);

/**
 * Read content of file into buffer
 *
 * @param buf Pointer to the buffer
 * @param nbytes Size of buf
 * @param path Source to read from
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_buf_from_file(void *buf, size_t nbytes, const char *path);
