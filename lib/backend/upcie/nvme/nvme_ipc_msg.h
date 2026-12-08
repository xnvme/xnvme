// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The NVMe domain of upcie_ipc.h
 *
 * A server holding NVMe controllers names this domain in its reply to
 * UPCIE_IPC_OP_VERSION, as NVME_IPC_DOMAIN_NAME and NVME_IPC_DOMAIN_MAJOR. The
 * commands of the domain travel in UPCIE_IPC_OP_DOMAIN, and their replies
 * come back in the same struct. Each starts with struct nvme_ipc_hdr, and the
 * dev_index of its upcie_ipc_hdr names the controller.
 *
 * The server does what a client of a controller must not do itself: admin
 * commands, and creating and deleting I/O queues. A client keeps the data
 * plane: it submits I/O on its own queues and rings its own doorbells.
 *
 * UPCIE_IPC_OP_DEVICE_REGION_EXPORT gives a dma-buf of the controller's
 * doorbells in BAR0, from SQ0TDBL to the end of the 4 KiB page that holds the
 * last doorbell of the I/O queues the controller allocated, as a GPU imports
 * them to submit I/O itself.
 *
 * A client in UPCIE_IPC_ARRANGEMENT_MEDIATED gets EPERM for every command of
 * the domain except NVME_IPC_OP_CTRLR. An admin command and an I/O queue
 * carry addresses that the controller accesses by DMA without validation by
 * the server, so a server implementing the domain answers them only for a
 * client in UPCIE_IPC_ARRANGEMENT_DELEGATED.
 *
 * The rest, the protocol does for every domain. A client attaches with UPCIE_IPC_OP_ATTACH and
 * maps BAR0 from the descriptor of UPCIE_IPC_OP_DEVICE_GET_REGION_INFO. It takes memory from the
 * heap with UPCIE_IPC_OP_HEAP_ALLOC, and makes its own memory reachable with UPCIE_IPC_OP_DMA_MAP
 * or UPCIE_IPC_OP_MAP_REPORT. The status of UPCIE_IPC_OP_STATUS carries struct nvme_ipc_status as
 * the domain's blob.
 *
 * A client's queues are deleted when it disconnects, with the rest of what it
 * held. When a reset of the controller succeeds, the server sends
 * NVME_IPC_OP_CTRLR_RESET to every client attached to it. The server holds the
 * controller's Asynchronous Event Request, and sends NVME_IPC_OP_ASYNC_EVENT
 * to every client attached to it when an event occurs.
 *
 * @file nvme_ipc_msg.h
 * @version 0.13.0
 */

#ifndef __UPCIE_NVME_IPC_MSG_H
#define __UPCIE_NVME_IPC_MSG_H

// clang-format off

/** The domain's name in the reply to UPCIE_IPC_OP_VERSION */
#define NVME_IPC_DOMAIN_NAME "nvme"
/** The domain's major version, after its name */
#define NVME_IPC_DOMAIN_MAJOR 1

/**
 * What a command of the domain asks for
 */
enum nvme_ipc_op {
	/** What the controller was opened with */
	NVME_IPC_OP_CTRLR = 1,
	/** An admin command, submitted on the client's behalf */
	NVME_IPC_OP_ADMIN_CMD = 2,
	/** An I/O queue pair, each queue in the heap or in memory the client mapped */
	NVME_IPC_OP_QPAIR_ALLOC = 3,
	/** An I/O queue pair handed back; 4 is not used */
	NVME_IPC_OP_QPAIR_FREE = 5,
	/** Notice: the controller was reset, and the client's I/O queue pairs are gone */
	NVME_IPC_OP_CTRLR_RESET = 6,
	/** Notice: the controller reported an asynchronous event */
	NVME_IPC_OP_ASYNC_EVENT = 7,
};

/**
 * The start of every command and reply of the domain
 */
struct nvme_ipc_hdr {
	/** The protocol's header, with UPCIE_IPC_OP_DOMAIN */
	struct upcie_ipc_hdr hdr;
	/** An enum nvme_ipc_op */
	uint32_t op;
	/** Reserved, zero */
	uint32_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_hdr) == 40, "nvme_ipc_hdr")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_hdr, op) == 32, "nvme_ipc_hdr.op")

/**
 * NVME_IPC_OP_CTRLR: what the controller was opened with
 *
 * A client checks base.cap against CAP read from its mapping of BAR0.
 */
struct nvme_ipc_ctrlr {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** Reply: CAP, CC, the timeouts and the queues allocated */
	struct nvme_controller_base base;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_ctrlr) == 64, "nvme_ipc_ctrlr")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_ctrlr, base) == 40, "nvme_ipc_ctrlr.base")

/**
 * NVME_IPC_OP_ADMIN_CMD: an admin command, submitted on the client's behalf
 *
 * The client puts device addresses of its own memory in the command, as it
 * does in its I/O commands; clients of one controller are one trust domain.
 * An admin command that completes with an error status does not fail
 * NVME_IPC_OP_ADMIN_CMD; the status is in cpl.
 */
struct nvme_ipc_admin_cmd {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** Command: what to submit */
	struct nvme_command cmd;
	/** Reply: what came back */
	struct nvme_completion cpl;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_admin_cmd) == 120, "nvme_ipc_admin_cmd")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_admin_cmd, cmd) == 40, "nvme_ipc_admin_cmd.cmd")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_admin_cmd, cpl) == 104, "nvme_ipc_admin_cmd.cpl")

/** In a queue's region: the server places the queue in the heap */
#define NVME_IPC_QUEUE_IN_HEAP 0

/**
 * Where a queue of NVME_IPC_OP_QPAIR_ALLOC goes
 */
struct nvme_ipc_queue_place {
	/**
	 * The region, as UPCIE_IPC_OP_DMA_MAP or UPCIE_IPC_OP_HEAP_ALLOC named
	 * it, or NVME_IPC_QUEUE_IN_HEAP, which no region handle is
	 */
	uint64_t region;
	/** The queue's offset in the region, on a 4 KiB page; zero in the heap */
	uint64_t offset;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_queue_place) == 16, "nvme_ipc_queue_place")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_queue_place, offset) == 8, "nvme_ipc_queue_place.offset")

/**
 * NVME_IPC_OP_QPAIR_ALLOC: an I/O queue pair
 *
 * Each queue goes in the heap, or in a region of the client's, at an offset:
 * memory it mapped with UPCIE_IPC_OP_DMA_MAP, as a memfd or the dma-buf of a
 * GPU, or memory it took with UPCIE_IPC_OP_HEAP_ALLOC. A mapping the client
 * reported has no handle, so a client maps memory for its queues with
 * UPCIE_IPC_OP_DMA_MAP. A GPU that submits I/O itself needs both queues in
 * memory it reads and writes, and a host doing P2P into device memory wants
 * only the CQ there, beside the data. The server holds the regions until the
 * queues are deleted. The reply gives the queues and the PRP scratch as heap
 * offsets; a heap queue standing in for a placed one is never used by the
 * controller.
 */
struct nvme_ipc_qpair_alloc {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** Reply: the queue pair, its queues and PRP scratch as heap offsets */
	struct nvme_ioqpair qpair;
	/** Command: where the SQ goes */
	struct nvme_ipc_queue_place sq;
	/** Command: where the CQ goes */
	struct nvme_ipc_queue_place cq;
	/** Command: entries wanted */
	uint16_t depth;
	/** Reserved, zero */
	uint16_t _rsvd;
	/** Command: none defined; zero */
	uint32_t flags;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_qpair_alloc) == 112, "nvme_ipc_qpair_alloc")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_alloc, qpair) == 40, "nvme_ipc_qpair_alloc.qpair")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_alloc, sq) == 72, "nvme_ipc_qpair_alloc.sq")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_alloc, cq) == 88, "nvme_ipc_qpair_alloc.cq")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_alloc, depth) == 104, "nvme_ipc_qpair_alloc.depth")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_alloc, flags) == 108, "nvme_ipc_qpair_alloc.flags")

/**
 * NVME_IPC_OP_QPAIR_FREE: an I/O queue pair handed back
 *
 * Also for a queue pair lost to a reset of the controller, which the server
 * then deletes nothing for; its qid is free again only after this, or after
 * the client goes, since the client may still ring the qid's doorbells.
 */
struct nvme_ipc_qpair_free {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** Command: the queue pair's identifier */
	uint32_t qid;
	/** Reserved, zero */
	uint32_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_qpair_free) == 48, "nvme_ipc_qpair_free")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_qpair_free, qid) == 40, "nvme_ipc_qpair_free.qid")

/**
 * NVME_IPC_OP_CTRLR_RESET: a notice that the controller dev_index names was
 * reset, and every I/O queue pair the client held on it is gone
 *
 * The server sends it, with UPCIE_IPC_HDR_FLAG_NO_REPLY, to each client
 * attached to the controller when a reset succeeds, and never drops it. The
 * client stops submitting on those queue pairs, hands each back with
 * NVME_IPC_OP_QPAIR_FREE, and may allocate new ones. NVME_IPC_OP_CTRLR
 * answers with the controller as it was set up again.
 */
struct nvme_ipc_ctrlr_reset {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** The resets of the controller since the server opened it, this one included */
	uint32_t generation;
	/** Reserved, zero */
	uint32_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_ctrlr_reset) == 48, "nvme_ipc_ctrlr_reset")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_ctrlr_reset, generation) == 40, "nvme_ipc_ctrlr_reset.generation")

/** The most bytes of a log page that NVME_IPC_OP_ASYNC_EVENT carries */
#define NVME_IPC_ASYNC_EVENT_LOG_NBYTES 4096

/**
 * NVME_IPC_OP_ASYNC_EVENT: a notice that the controller dev_index names
 * completed an Asynchronous Event Request
 *
 * The server keeps an Asynchronous Event Request in flight on the controller,
 * and a client gets EPERM for one of its own. When the request completes, the
 * server reads the log page that the event names, with Retain Asynchronous
 * Event cleared, so the controller reports that type of event again. It does
 * so for the Error Information log page (the newest entry), the SMART / Health
 * Information log page, the Firmware Slot Information log page and the Changed
 * Namespace List log page. Then it submits the request again, and sends this
 * notice to each client attached to the controller, without dropping it. For
 * any other log page, log_nbytes is 0, and the client reads the log page with
 * NVME_IPC_OP_ADMIN_CMD.
 *
 * The notice carries the log_nbytes bytes of log that were read and no more, so
 * its nbytes is offsetof(struct nvme_ipc_async_event, log) + log_nbytes. A
 * client that agreed to messages shorter than that gets the notice without the
 * log, with log_nbytes 0; since the server read the log page with Retain
 * Asynchronous Event cleared, the Changed Namespace List, 4096 bytes, reaches
 * only a client that agreed to messages of 4144 bytes or more.
 */
struct nvme_ipc_async_event {
	/** The header */
	struct nvme_ipc_hdr hdr;
	/** Dword 0 of the request's completion: event type, information and log page */
	uint32_t cdw0;
	/** Bytes of log that the server read; 0 when it read none */
	uint32_t log_nbytes;
	/** The log page, its first log_nbytes bytes */
	uint8_t log[NVME_IPC_ASYNC_EVENT_LOG_NBYTES];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_async_event) == 4144, "nvme_ipc_async_event")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_async_event, cdw0) == 40, "nvme_ipc_async_event.cdw0")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_async_event, log_nbytes) == 44, "nvme_ipc_async_event.log_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_async_event, log) == 48, "nvme_ipc_async_event.log")

/**
 * A controller in the domain's blob of the status
 */
struct nvme_ipc_status_ctrlr {
	/** I/O Submission Queues allocated, by Number of Queues */
	uint16_t nsqa;
	/** I/O Completion Queues allocated, by Number of Queues */
	uint16_t ncqa;
	/** I/O queue pairs the clients hold */
	uint32_t nqpairs;
	/** Dma-bufs mapped with UPCIE_IPC_OP_DMA_MAP that the controller reaches */
	uint32_t ndmabufs;
	/** Reserved, zero */
	uint32_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_status_ctrlr) == 16, "nvme_ipc_status_ctrlr")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_status_ctrlr, nqpairs) == 4, "nvme_ipc_status_ctrlr.nqpairs")
UPCIE_STATIC_ASSERT(offsetof(struct nvme_ipc_status_ctrlr, ndmabufs) == 8, "nvme_ipc_status_ctrlr.ndmabufs")

/**
 * The domain's blob of the status: an entry per controller, in the order of
 * the status's devices, each ctrlr_nbytes long
 */
struct nvme_ipc_status {
	/** Entries that follow */
	uint32_t nctrlrs;
	/** Each struct nvme_ipc_status_ctrlr */
	uint32_t ctrlr_nbytes;
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_ipc_status) == 8, "nvme_ipc_status")

// clang-format on

#endif /* __UPCIE_NVME_IPC_MSG_H */
