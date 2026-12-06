/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * A queue as xnvme_queue_get_info() describes it, and the memory it lies in
 *
 * The header compiles on its own, without libxnvme.h, as C, C++, CUDA, HIP and OpenCL C, so
 * that code running on an accelerator reads the same description as the process that created
 * the queue. libxnvme.h includes it.
 *
 * @file libxnvme_queue_info.h
 */
#ifndef __LIBXNVME_QUEUE_INFO_H
#define __LIBXNVME_QUEUE_INFO_H

#ifdef __OPENCL_C_VERSION__
#ifndef __XNVME_OPENCL_STDINT
#define __XNVME_OPENCL_STDINT
// OpenCL C names the fixed-width types otherwise, and has no stdint.h
typedef ulong uint64_t;
typedef uint uint32_t;
typedef ushort uint16_t;
typedef uchar uint8_t;
typedef int int32_t;
#endif
#define XNVME_QUEUE_INFO_ASSERT_(cond, msg) _Static_assert(cond, msg);
#else
#include <stdint.h>
#if defined(__cplusplus)
#define XNVME_QUEUE_INFO_ASSERT_(cond, msg) static_assert(cond, msg);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define XNVME_QUEUE_INFO_ASSERT_(cond, msg) _Static_assert(cond, msg);
#else
#define XNVME_QUEUE_INFO_ASSERT_(cond, msg)
#endif
#endif

/**
 * The interface through which a queue reaches the device, see ::xnvme_queue_info
 *
 * One per asynchronous interface that '--async' selects; the values do not change.
 *
 * @enum xnvme_queue_iface
 */
enum xnvme_queue_iface {
	XNVME_QUEUE_IFACE_OTHER           = 0,  ///< An interface this enum does not name
	XNVME_QUEUE_IFACE_NVME_PCIE       = 1,  ///< upcie: an NVMe queue pair; 'nvme' is valid
	XNVME_QUEUE_IFACE_EMU             = 2,  ///< emu
	XNVME_QUEUE_IFACE_THRPOOL         = 3,  ///< thrpool
	XNVME_QUEUE_IFACE_POSIX           = 4,  ///< posix
	XNVME_QUEUE_IFACE_LIBAIO          = 5,  ///< libaio
	XNVME_QUEUE_IFACE_IO_URING        = 6,  ///< io_uring
	XNVME_QUEUE_IFACE_IO_URING_CMD    = 7,  ///< io_uring_cmd
	XNVME_QUEUE_IFACE_IO_URING_DMABUF = 8,  ///< io_uring_dmabuf
	XNVME_QUEUE_IFACE_SPDK            = 9,  ///< spdk
	XNVME_QUEUE_IFACE_LIBVFN          = 10, ///< libvfn
	XNVME_QUEUE_IFACE_RDMA            = 11, ///< rdma
	XNVME_QUEUE_IFACE_IOCP            = 12, ///< iocp
	XNVME_QUEUE_IFACE_IOCP_TH         = 13, ///< iocp_th
	XNVME_QUEUE_IFACE_IO_RING         = 14, ///< io_ring
	XNVME_QUEUE_IFACE_KQUEUE          = 15, ///< kqueue
	XNVME_QUEUE_IFACE_NIL             = 16, ///< nil
};

/**
 * Where memory lies, see ::xnvme_mem_info
 *
 * @enum xnvme_mem_kind
 */
enum xnvme_mem_kind {
	XNVME_MEM_KIND_NONE   = 0, ///< Nothing is described
	XNVME_MEM_KIND_HOST   = 1, ///< System memory
	XNVME_MEM_KIND_DEVICE = 2, ///< Memory on a PCIe device, for example a GPU's VRAM
	XNVME_MEM_KIND_MMIO   = 3, ///< Registers in a BAR; written with aligned 32-bit stores
};

/**
 * A range of memory: where it lies, where it is addressed, and how another device imports it
 *
 * A device given the memory decides from the description whether it can reach it: memory of its
 * own, host memory where its mapping of host memory covers it, and memory of another device by
 * importing 'dmabuf_fd'. 'va' is the address of the memory in this process: the address that
 * memory registered with xnvme_buf_register_dmabuf() was registered at, and for MMIO, this
 * process's mapping of the registers. 'dmabuf_fd' is a descriptor of this process, valid as long
 * as xNVMe holds the memory; a party that keeps the memory longer duplicates it. 'owner' encodes
 * the PCI address as domain << 16 | bus << 8 | device << 3 | function.
 *
 * xnvme_buf_register_dmabuf() takes the description of a dma-buf in the same struct, and memory
 * in a dma-buf is described as it was registered.
 *
 * @struct xnvme_mem_info
 */
struct xnvme_mem_info {
	uint32_t kind;          ///< Where it lies, see ::xnvme_mem_kind
	uint32_t owner;         ///< For DEVICE and MMIO, the owner's PCI address; 0 when not known
	uint64_t va;            ///< Its start; 0 when not mapped in that address space
	uint64_t nbytes;        ///< Its length
	uint64_t dmabuf_offset; ///< Where the start of 'va' lies in the dma-buf
	int32_t dmabuf_fd;      ///< A dma-buf holding it, or -1 when there is none
	uint32_t rsvd[3];       ///< Zero
};
XNVME_QUEUE_INFO_ASSERT_(sizeof(struct xnvme_mem_info) == 48, "Incorrect size")

/**
 * A queue as xnvme_queue_get_info() describes it
 *
 * 'iface' names how the queue reaches the device. Only a user-space driver of the queue needs
 * the rest: with ::XNVME_QUEUE_IFACE_NVME_PCIE, 'nvme' holds the queue pair, and for an external
 * queue 'sq', 'cq' and 'doorbells' describe its memory; otherwise they are zero. That is
 * everything the program that drives an external queue needs, and what a device turns the queue
 * down by, for example when it reaches neither the queue memory nor the doorbells. The program
 * writes submission queue entries of 'sqe_nbytes' into 'sq', writes the new tail at byte offset
 * 'sqdb' of 'doorbells', and reaps completion queue entries of 'cqe_nbytes' from 'cq', whose phase
 * tag is 'phase' in the first pass over the completion queue and alternates with each pass after
 * it, then writes the new head at byte offset 'cqdb' of 'doorbells'. It orders its entries before
 * the tail with a store barrier. The page of doorbells at 'doorbells.va' is mapped into this
 * process when xnvme_queue_get_info() returns, so that a GPU runtime can register it as I/O
 * memory, for example with cuMemHostRegister() or hipHostRegister().
 *
 * With ::XNVME_QUEUE_IFACE_NVME_PCIE, 'regs' holds the controller's registers as read at the
 * call, so that the program needs no mapping of the page of registers: CAP gives the queue size
 * limit (MQES), the doorbell stride (DSTRD) and the minimum page size (MPSMIN), VS the version of
 * the specification, and CSTS whether the controller is ready (RDY) or has failed (CFS).
 *
 * @struct xnvme_queue_info
 */
struct xnvme_queue_info {
	uint32_t iface;    ///< How the queue reaches the device, see ::xnvme_queue_iface
	uint32_t capacity; ///< Commands outstanding at most
	uint8_t reap;      ///< 1 when created with 'reap', see ::xnvme_queue_opts
	uint8_t iopoll;    ///< 1 when created with 'iopoll'
	uint8_t sqpoll;    ///< 1 when created with 'sqpoll'
	uint8_t external;  ///< 1 when created with 'external'
	uint8_t rsvd[20];  ///< Zero

	struct {
		uint32_t qid;        ///< The identifier of the queue pair at the controller
		uint32_t depth;      ///< The number of entries in each of the two queues
		uint16_t sqe_nbytes; ///< The length of a submission queue entry
		uint16_t cqe_nbytes; ///< The length of a completion queue entry
		uint32_t sqdb;    ///< Byte offset of the SQ tail doorbell in the doorbell dma-buf
		uint32_t cqdb;    ///< Byte offset of the CQ head doorbell in the doorbell dma-buf
		uint32_t phase;   ///< The phase tag of the completions of the first pass, 1
		uint32_t rsvd[2]; ///< Zero
	} nvme;                   ///< Valid with ::XNVME_QUEUE_IFACE_NVME_PCIE, zero otherwise

	struct xnvme_mem_info sq;        ///< The submission queue; external only
	struct xnvme_mem_info cq;        ///< The completion queue; external only
	struct xnvme_mem_info doorbells; ///< The page of doorbells from SQ0TDBL; external only

	struct {
		uint64_t cap;  ///< Controller Capabilities (CAP)
		uint32_t vs;   ///< Version (VS)
		uint32_t csts; ///< Controller Status (CSTS)
	} regs;                ///< Valid with ::XNVME_QUEUE_IFACE_NVME_PCIE, zero otherwise
};
XNVME_QUEUE_INFO_ASSERT_(sizeof(struct xnvme_queue_info) == 224, "Incorrect size")

#undef XNVME_QUEUE_INFO_ASSERT_

#endif /* __LIBXNVME_QUEUE_INFO_H */
