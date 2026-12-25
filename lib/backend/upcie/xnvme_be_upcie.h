// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_H
#define __INTERNAL_XNVME_BE_UPCIE_H
#include <pthread.h>
#include <stdatomic.h>

#include <xnvme_be.h>
#include <xnvme_be_cref.h>
#include <xnvme_queue.h>

#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

/**
 * Default heap size used for the host DMA heap (upcie) and the GPU device heap
 * (upcie-cuda) when xnvme_opts leaves the size unset (0)
 */
#define XNVME_BE_UPCIE_DEFAULT_HEAP_SIZE (1024ULL * 1024 * 1024)

#define XNVME_BE_UPCIE_DOORBELL_OFFSET 0x1000

/**
 * Heap offsets of a queue-pair's allocations
 *
 * Recorded at create so delete can hand the same offsets back to the heap.
 */
struct xnvme_be_upcie_qpair_offsets {
	size_t sq;  ///< Heap offset of the SQ
	size_t cq;  ///< Heap offset of the CQ
	size_t prp; ///< Heap offset of the per-request PRP scratch
};

struct xnvme_queue_upcie {
	struct xnvme_queue_base base;
	struct nvme_qpair qpair;
	struct xnvme_be_upcie_qpair_offsets offsets;
	uint64_t served_gone_ns; ///< When the server was found gone; 0 while it answers
	void *cq_gpu;            ///< XNVME_QUEUE_P2P_CQ_MIRROR: the CQ the controller writes
	uint32_t pokes_idle;     ///< Pokes since the last completion
	int cqmirror_slot;
	int doorbells_fd;       ///< External: the doorbell page as a dma-buf, or -1
	uint8_t _rvds[124];
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_queue_upcie) == XNVME_BE_QUEUE_STATE_NBYTES,
		    "Incorrect size")

/**
 * How the target is attached, and with it how the DMA heap is wired up.
 *
 * Decided at ctrlr_init from the kernel driver bound to the BDF.
 */
enum xnvme_be_upcie_mode {
	XNVME_BE_UPCIE_MODE_UNSET = 0,
	XNVME_BE_UPCIE_MODE_VFIO_CDEV,  ///< vfio-cdev + iommufd + memfd
	XNVME_BE_UPCIE_MODE_UIO_LUT,    ///< uio_pci_generic + hugepages + LUT translator
	XNVME_BE_UPCIE_MODE_VFIO_TYPE1, ///< vfio-pci + legacy type1 container
};

/**
 * How one controller is attached, one member per mode
 *
 * Which member carries state follows xnvme_be_upcie_rte.mode; the rest stay
 * zeroed. Grouped so the controller struct says "attachment" once rather
 * than interleaving three modes' bookkeeping with everything else.
 */
struct xnvme_be_upcie_ctrlr_attach {
	struct nvme_dmamem_vfio_ctx vfio;   ///< VFIO_CDEV: vfio-cdev + iommufd state
	struct nvme_dmamem_uio_ctx uio;     ///< UIO_LUT: pci_bar_map state
	struct nvme_dmamem_type1_ctx type1; ///< VFIO_TYPE1: device fd state
	struct vfio_group type1_group;      ///< VFIO_TYPE1: owned per controller
	int type1_group_attached;           ///< Whether type1_group is set_container'd
};

/**
 * Shared controller state, one per physical controller, managed by cref.
 */
struct xnvme_be_upcie_ctrlr {
	struct nvme_controller *ctrl;
	struct xnvme_be_upcie_ctrlr_attach attach;
	struct nvme_qpair sync; ///< Shared submission/completion queue for synchronous IOs
	struct xnvme_be_upcie_qpair_offsets sync_offsets; ///< Heap offsets of the sync qpair
	struct nvme_request admin_prp; ///< PRP scratch for admin payloads, this controller's own

	int index;                        ///< The server's index for it, which requests name
	void *bar0;                       ///< This process's mapping of this BAR0
	uint64_t bar0_nbytes;             ///< How much of it
	struct nvme_controller_base base; ///< What the server opened the controller with
	char bdf[16];                     ///< The controller, as the server names it
	int attached;                     ///< Whether base and bdf came from the server
};

#include <xnvme_be_upcie_state.h>

int
xnvme_be_upcie_ctrlr_qpair_create_at(struct xnvme_dev *dev, uint64_t sq_addr, uint64_t cq_addr,
				     uint16_t depth, uint32_t *qid);

/** Delete a pair from xnvme_be_upcie_ctrlr_qpair_create_at(); its memory is the caller's */
int
xnvme_be_upcie_ctrlr_qpair_delete_id(struct xnvme_dev *dev, uint32_t qid);

/** VFIO_CDEV mode: one iommufd handle with one IOAS, shared by all controllers */
struct xnvme_be_upcie_rte_cdev {
	struct iommufd iommufd;
	int iommufd_alive; ///< Whether the iommufd handle is open
	int ioas_alive;    ///< Whether an IOAS is allocated on it
};

/** VFIO_TYPE1 mode: one legacy container, the first controller sets the iommu */
struct xnvme_be_upcie_rte_type1 {
	struct vfio_container container;
	int container_alive; ///< Whether the container is open
	int iommu_set;       ///< Whether VFIO_SET_IOMMU has been applied to it
};

/**
 * The DMA memory every controller allocates from, whatever the mode
 *
 * The `_alive` flags say how far bring-up got, so teardown unwinds exactly
 * what was set up and in the reverse order.
 */
struct xnvme_be_upcie_rte_mem {
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct dmamem dmem;
	struct dmamem_heap heap;
	int hp_alive;   ///< Whether hp holds an allocation
	int dmem_alive; ///< Whether dmem wraps hp
	int heap_alive; ///< Whether heap is initialized
};

/**
 * This process's view of a runtime another process owns; zeroed in the owner
 *
 * `sock` is the one connection to the server, for every controller this process uses, since
 * each request names its controller. The server releases what this process holds when the
 * socket closes.
 */
struct xnvme_be_upcie_rte_connection {
	int alive;                             ///< Whether this process is a client of a server
	void *heap_base;                       ///< This process's mapping of the server's heap
	uint64_t heap_nbytes;                  ///< How much of it
	int sock;                              ///< To the server; 0 when not connected
	struct nvme_cplane_iommu_handle iommu; ///< The server's, where the heap sits at its IOVA
};

/**
 * State used across multiple instances of controllers/namespaces
 *
 * One dmamem_heap regardless of mode, so every controller allocates queues,
 * PRP scratch and data buffers from the same offset space. It sits on a
 * hostmem_hugepage whose borrowed phys_lut resolves addresses at submit time.
 */
struct xnvme_be_upcie_rte {
	enum xnvme_be_upcie_mode mode;
	struct xnvme_be_upcie_rte_cdev cdev;
	struct xnvme_be_upcie_rte_type1 type1;
	struct xnvme_be_upcie_rte_mem mem;
	struct xnvme_be_upcie_rte_connection connection; ///< Set when another process owns this
	int is_initialized;
};

extern struct xnvme_be_upcie_rte g_upcie_rte;

extern struct xnvme_be_mem g_xnvme_be_upcie_mem;
extern struct xnvme_be_admin g_xnvme_be_upcie_admin;
extern struct xnvme_be_sync g_xnvme_be_upcie_sync;
extern struct xnvme_be_async g_xnvme_be_upcie_async;
extern struct xnvme_be_dev g_xnvme_be_upcie_dev;

// Attachment: driver probing, mode selection and vfio wiring (xnvme_be_upcie_vfio.c)
int
xnvme_be_upcie_get_driver_name(const char *bdf, char *driver_name, size_t driver_name_len);

int
xnvme_be_upcie_mode_from_driver(const char *bdf, const char *driver_name,
				enum xnvme_be_upcie_mode *mode, char *cdev_path,
				size_t cdev_path_len);

int
xnvme_be_upcie_type1_attach(struct xnvme_be_upcie_ctrlr *ctrlr, const char *bdf);

// Runtime and device lifecycle (xnvme_be_upcie_dev.c)
/**
 * Address-space width the DMA-address table is sized for; 0 for the default.
 *
 * Read from XNVME_UPCIE_VA_BITS. See the definition for what it costs and when
 * lowering it is warranted.
 */
int
xnvme_be_upcie_va_bits(void);

/**
 * IOVA the host heap is mapped at on the vfio-pci paths, where not at its address
 *
 * Read from XNVME_UPCIE_HOST_IOVA_BASE.
 */
uint64_t
xnvme_be_upcie_host_iova_base(void);

/**
 * Whether the host heap is to be mapped at an IOVA equal to its address
 *
 * @return 1 unless XNVME_UPCIE_HOST_IOVA_BASE is set, then 0
 */
int
xnvme_be_upcie_host_iova_at_va(void);

/**
 * IOVA the device-memory window starts at, which the host heap has to stay clear of
 *
 * Read from XNVME_UPCIE_IOVA_BASE.
 */
uint64_t
xnvme_be_upcie_iova_base(void);

/**
 * Whether host memory at an IOVA equal to its address stays clear of the device-memory window
 *
 * @return 0 when it does, -ERANGE when it does not
 */
int
xnvme_be_upcie_iova_window_clear(uint64_t iova, uint64_t nbytes);

int
xnvme_be_upcie_iova_range_required(void);

/** Call once `bdf` has attached; the IOAS knows its reserved regions only then */
int
xnvme_be_upcie_iova_range_open(struct xnvme_be_upcie_iova_range *range, const char *bdf);

int
xnvme_be_upcie_iova_range_attach(struct xnvme_be_upcie_iova_range *range, const char *bdf);

/** Destroy the dmamem built on the range first; its mappings go with the range */
void
xnvme_be_upcie_iova_range_close(struct xnvme_be_upcie_iova_range *range);

void
xnvme_be_upcie_dev_close(struct xnvme_dev *dev);
int
xnvme_be_upcie_dev_open(struct xnvme_dev *dev);
void *
xnvme_be_upcie_ctrlr_init(struct xnvme_dev *dev);
int
xnvme_be_upcie_ctrlr_term(void *handle);

/**
 * The admin, sync and async paths, shared by `upcie`, `upcie-cuda` and `upcie-hip`
 *
 * They translate payloads through the per-device dmamem in
 * xnvme_be_upcie_state, so the same implementation serves host and device
 * memory. The GPU backends wire these into their own xnvme_be_{admin,sync,
 * async} in xnvme_be_upcie_{cuda,hip}.c.
 */
int
xnvme_be_upcie_dmamem_map(struct dmamem *dmem, void *vaddr, size_t nbytes, uint64_t *phys);

int
xnvme_be_upcie_dmamem_unmap(struct dmamem *dmem, void *vaddr);

/** Build a dmamem over a region the server described; the caller runs dmamem_destroy() on it */
int
xnvme_be_upcie_dmem_from_desc(struct dmamem *dmem, void *base,
			      const struct hostmem_shared_desc *desc, enum dmamem_backing backing,
			      uint32_t page_size);

/** Register `dmabuf_fd` with the server of `ctrlr`; the caller closes the descriptor afterwards */
int
xnvme_be_upcie_served_mem_map(struct dmamem *dmem, struct xnvme_be_upcie_ctrlr *ctrlr,
			      int dmabuf_fd, void *vaddr, size_t nbytes, uint32_t page_size);

/** Give back the registrations of `vaddr` with the server, through every controller */
int
xnvme_be_upcie_served_mem_unmap(struct dmamem *dmem, void *vaddr);

/** Whether `vaddr` is registered with the server through `ctrlr` */
int
xnvme_be_upcie_served_mem_reaches(struct xnvme_be_upcie_ctrlr *ctrlr, void *vaddr);

/** Give back the registrations of `dmem` with the server, those made through `ctrlr` or all */
void
xnvme_be_upcie_served_mem_unmap_all(struct dmamem *dmem, struct xnvme_be_upcie_ctrlr *ctrlr);

struct xnvme_buf_reg;

/**
 * The dmamem a payload at `buf` translates through: that of the dma-bufs registered with
 * xnvme_buf_register_dmabuf() on the upcie interface where `buf` is in one, else `dmem`
 */
struct dmamem *
xnvme_be_upcie_dmem_of(struct dmamem *dmem, void *buf);

/**
 * Describe [vaddr, vaddr + nbytes) of the heap or of a registration: host memory, or for a
 * dma-buf registration, the kind its exporter gives and the offset in the dma-buf
 */
void
xnvme_be_upcie_mem_describe(void *vaddr, size_t nbytes, struct xnvme_mem_info *mem);

/**
 * The device address of [vaddr, vaddr + nbytes), which must lie in the heap or in one
 * registration and occupy contiguous device addresses; -EINVAL where it does not
 */
int
xnvme_be_upcie_mem_iova_contiguous(void *vaddr, size_t nbytes, uint64_t *iova);

/**
 * Where [vaddr, vaddr + nbytes) lies in what the server of `ctrlr` holds: the offset of its
 * dma-buf registration with the server, and its offset in that; -ENOTSUP where it lies in no
 * dma-buf registration made with that server
 */
int
xnvme_be_upcie_served_mem_locate(struct xnvme_be_upcie_ctrlr *ctrlr, void *vaddr, size_t nbytes,
				 uint64_t *desc_offset, uint64_t *offset);

/** The dmamem every payload of `dvec` translates through, as xnvme_be_upcie_dmem_of() gives it;
 * NULL when they translate through different ones */
struct dmamem *
xnvme_be_upcie_dmem_of_iov(struct dmamem *dmem, struct iovec *dvec, size_t dvec_cnt);

/** Give back the dma-bufs the upcie interface registered through `ctrlr`, or all of them where
 * `ctrlr` is NULL */
void
xnvme_be_upcie_dmabufs_term(struct xnvme_be_upcie_ctrlr *ctrlr);

/** Count a registration of `dmem` holding the range, or leave memory in the heap at `heap` be;
 * -ENOENT when the range is to be registered */
int
xnvme_be_upcie_buf_reg_ref(struct dmamem *dmem, uint64_t heap, size_t heap_nbytes, void *vaddr,
			   size_t nbytes);

/** -EBUSY when a registration of `dmem` holds the range but starts below `vaddr`, or starts at
 * `vaddr` with another size or another dma-buf than `fd`; a dma-buf is registered whole, so either
 * names another dma-buf */
int
xnvme_be_upcie_dmabuf_check_base(struct dmamem *dmem, int fd, void *vaddr, size_t nbytes);

/** Record the dma-buf `fd` with the registration of `dmem` at `vaddr`, for
 * xnvme_be_upcie_dmabuf_check_base() */
void
xnvme_be_upcie_dmabuf_set_ident(struct dmamem *dmem, int fd, void *vaddr, size_t nbytes);

/** Give back a reference of the registration holding `vaddr`; `last` is set to the registration
 * when that was its last, to unregister and remove, and to NULL otherwise */
int
xnvme_be_upcie_buf_reg_unref(struct dmamem *dmem, uint64_t heap, size_t heap_nbytes, void *vaddr,
			     struct xnvme_buf_reg **last);

/**
 * The IOAS or container that memory of this process maps into, at an IOVA equal to its address
 *
 * @return 1 with iommu filled where the heap sits in it that way, through this process's
 * IOAS or container or the server's, 0 otherwise
 */
int
xnvme_be_upcie_mem_map_iommu(struct nvme_cplane_iommu_handle *iommu);

/** Unregister what is still registered; the IOAS or the connection holding it is going away */
void
xnvme_be_upcie_buf_regs_term(void);

/**
 * Translate the metadata buffer `mbuf` of `mbuf_nbytes` to the value of a command's MPTR
 *
 * MPTR addresses one physically contiguous buffer. Under DMAMEM_XLATE_LUT, dmamem_va_to_iova()
 * is defined only inside a registration, and debug builds of uPCIe assert on any other address,
 * and a registration, such as of a dma-buf, need not be contiguous beyond one granule. The table
 * is read here as in xnvme_be_upcie_dmem_of(), since the registry's list, which
 * dmamem_registry_contains() walks, changes under xnvme_buf_unregister() on another device.
 *
 * @return 0 on success, -EINVAL when a byte of `mbuf` lies outside the registrations, or the
 *         granules of `mbuf` are not contiguous in the address space of the device
 */
static inline int
xnvme_be_upcie_mptr(struct dmamem *dmem, void *mbuf, size_t mbuf_nbytes, uint64_t *mptr)
{
	const struct dmamem_registry *registry = &dmem->registry;
	uint64_t va, first, last;

	if (DMAMEM_XLATE_LUT != dmem->translator) {
		*mptr = dmamem_va_to_iova(dmem, mbuf);
		return 0;
	}
	va    = (uint64_t)(uintptr_t)mbuf;
	first = va >> registry->gran_shift;
	last  = (va + (mbuf_nbytes ? mbuf_nbytes : 1) - 1) >> registry->gran_shift;
	if (!registry->lut_phys || (last < first) || (last >= registry->lut_capacity)) {
		return -EINVAL;
	}
	for (uint64_t slot = first; slot <= last; ++slot) {
		uint64_t expected =
			registry->lut_phys[first] + ((slot - first) << registry->gran_shift);

		if (!registry->lut_phys[slot] || (registry->lut_phys[slot] != expected)) {
			return -EINVAL;
		}
	}
	*mptr = registry->lut_phys[first] + (va & registry->gran_mask);

	return 0;
}

int
xnvme_be_upcie_queue_init(struct xnvme_queue *queue, int opts);
/**
 * Create the queue pair of a queue whose submission or completion queue the caller placed, see
 * struct xnvme_queue_opts
 */
int
xnvme_be_upcie_queue_get_info(struct xnvme_queue *queue, struct xnvme_queue_info *info);

/** Delete a queue created with 'external', whose memory is the caller's */
int
xnvme_be_upcie_queue_term_external(struct xnvme_queue *queue);

int
xnvme_be_upcie_queue_init_placed(struct xnvme_queue *queue, const struct xnvme_queue_opts *opts);
int
xnvme_be_upcie_queue_term(struct xnvme_queue *queue);
int
xnvme_be_upcie_queue_poke(struct xnvme_queue *queue, uint32_t max);
int
xnvme_be_upcie_queue_reap(struct xnvme_queue *queue, struct xnvme_cmd_ctx **completions,
			  uint32_t max, uint32_t *ncompleted);
int
xnvme_be_upcie_async_cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
			    size_t mbuf_nbytes);
int
xnvme_be_upcie_async_cmd_iov(struct xnvme_cmd_ctx *ctx, struct iovec *dvec, size_t dvec_cnt,
			     size_t dvec_nbytes, void *mbuf, size_t mbuf_nbytes);
int
xnvme_be_upcie_sync_cmd_admin(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes,
			      void *mbuf, size_t mbuf_nbytes);

#endif /* __INTERNAL_XNVME_BE_UPCIE */
