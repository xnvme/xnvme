// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_IPC_CLIENT_H
#define __INTERNAL_XNVME_BE_UPCIE_IPC_CLIENT_H
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>

/**
 * Connect `conn` to the server at `path` and settle the version, as upcie_ipc_conn_open_as()
 *
 * The path lies in a directory anyone may write, and a client maps what the server hands over,
 * so a server that runs as neither root nor this user is refused.
 *
 * @param flags UPCIE_IPC_VERSION_FLAG_OBSERVER to be an observer only, or 0
 *
 * @return 0 on success, -EPERM for a server of another user, -EAGAIN when the listener at `path`
 *         did not take the connection within a second, negative errno as upcie_ipc_conn_open_as()
 *         otherwise
 */
int
xnvme_be_upcie_ipc_client_conn_open(struct upcie_ipc_conn *conn, const char *path, uint32_t flags);

/**
 * Connect to the server of `homi_id` over the uPCIe device server protocol, attach `bdf`, and map
 * the heap, and with `ctrlr` BAR0 into it
 *
 * The process has one connection, which every controller it attaches shares; the first call opens
 * it, and sets g_upcie_rte.connection and g_upcie_rte.mem.dmem.
 *
 * @param ctrlr Filled with the controller, or NULL to map the heap alone
 *
 * @return 0 on success, -ENOENT when nobody serves `homi_id` over the protocol, -ENODEV when the
 * server does not hold `bdf`, -EPROTONOSUPPORT when it serves another domain, another negative
 * errno on error
 */
int
xnvme_be_upcie_ipc_client_init_connection(uint32_t homi_id, const char *bdf,
					  struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Detach from the controller of `ctrlr`, once its queue pairs are handed back
 *
 * @return 0 on success, -EBUSY while the process holds queue pairs on it, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_detach(struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Have the server submit the admin command `cmd` on `ctrlr`; the completion lands in `cpl`
 *
 * @return 0 when the command completed, whatever its status, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_admin(struct xnvme_be_upcie_ctrlr *ctrlr, const struct nvme_command *cmd,
				struct nvme_completion *cpl);

/**
 * Have the server create an I/O queue pair of `depth` entries in the heap
 *
 * @return 0 on success, with the queues and the PRP scratch as heap offsets in `allocation`, and
 * xnvme_be_upcie_ipc_client_lost() of the controller at the reply in `lost` unless it is NULL,
 * negative errno on error
 */
int
xnvme_be_upcie_ipc_client_qpair_alloc(struct xnvme_be_upcie_ctrlr *ctrlr, uint16_t depth,
				      struct nvme_ioqpair *allocation, uint32_t *lost);

/**
 * Have the server create an I/O queue pair of `depth` entries with the SQ at `sq` and the CQ at
 * `cq`; NULL puts a queue in the heap
 *
 * The memory must come from xnvme_be_upcie_ipc_client_heap_alloc(), or be registered through
 * xnvme_be_upcie_ipc_client_register(), whose registrations have region handles to name them by.
 *
 * @return 0 on success, with the stand-in queues and the PRP scratch as heap offsets in
 * `allocation` and the count in `lost` as xnvme_be_upcie_ipc_client_qpair_alloc(), -EINVAL for a
 * queue in memory that is not registered, -EOPNOTSUPP for one in registered memory that no region
 * handle covers or where the controller does not reach it at one address, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_qpair_alloc_at(struct xnvme_be_upcie_ctrlr *ctrlr, uint16_t depth,
					 const void *sq, const void *cq,
					 struct nvme_ioqpair *allocation, uint32_t *lost);

/**
 * Export `[offset, offset + nbytes)` of the doorbells in BAR0 of `ctrlr` as a dma-buf
 *
 * @return 0 on success, with the dma-buf in `fd`, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_doorbells_export(struct xnvme_be_upcie_ctrlr *ctrlr, uint64_t offset,
					   uint64_t nbytes, int *fd);

/** Hand the queue pair `qid` back; the server deletes it */
int
xnvme_be_upcie_ipc_client_qpair_free(struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid);

/**
 * Allocate `nbytes` of the server's heap
 *
 * @return The memory, NULL with errno set on error
 */
void *
xnvme_be_upcie_ipc_client_heap_alloc(size_t nbytes);

/** Give back memory of xnvme_be_upcie_ipc_client_heap_alloc() */
int
xnvme_be_upcie_ipc_client_heap_free(void *buf);

/**
 * Make [vaddr, vaddr + nbytes) reachable by the controllers, and translatable through
 * g_upcie_rte.mem.dmem
 *
 * @param fd A dma-buf of the memory, or -1 for memory of this process, which it maps into the
 * server's IOMMU address space itself and reports, or without an IOMMU reports by the physical
 * addresses of its pages
 *
 * @return 0 on success, -EOPNOTSUPP for memory of this process where the server passed an
 * IOMMU address space this process cannot map into, -EPERM without an IOMMU where pagemap gives
 * no physical addresses, as without CAP_SYS_ADMIN, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_register(void *vaddr, size_t nbytes, int fd);

/** Undo xnvme_be_upcie_ipc_client_register() */
int
xnvme_be_upcie_ipc_client_unregister(void *vaddr);

/**
 * The alignment memory of this process must have to be registered: the smallest page the IOMMU
 * maps, where larger than the CPU's, or without an IOMMU the registry's granule
 *
 * @return 0 on success, -ENOSYS where memory of this process cannot be registered
 */
int
xnvme_be_upcie_ipc_client_alignment(size_t *align);

/**
 * Unmap the BAR0 mapping of `ctrlr`, also when a removal replaced it
 */
void
xnvme_be_upcie_ipc_client_bar0_unmap(struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * The RESET and REMOVED notices of the controller at the server's `index` so far; a queue made
 * before the last of them is no longer on the controller. The reply to QPAIR_ALLOC arrives after
 * the notices of what the server did before it, so the count at the reply, which
 * xnvme_be_upcie_ipc_client_qpair_alloc() gives, is that of the queue pair.
 */
uint32_t
xnvme_be_upcie_ipc_client_lost(uint32_t index);

/** Whether the server ended the connection; notices waiting on it are taken */
int
xnvme_be_upcie_ipc_client_server_gone(void);

/**
 * A descriptor that polls readable while an event of the controller at the server's `index` may
 * wait: an epoll of the queue's eventfd and of the connection's socket
 *
 * @return The descriptor, which the queue owns, -ENOTSUP in a process that serves itself,
 *         -ENOTCONN while not attached to `index`, negative errno on error
 */
int
xnvme_be_upcie_ipc_client_event_fd(uint32_t index);

/**
 * Take the notices that wait on the connection, then the oldest event of the controller at the
 * server's `index`
 *
 * @return 0 on success, -EAGAIN when no event waits, -ENOTCONN when none waits and the server
 *         ended the connection, or while not attached to `index`
 */
int
xnvme_be_upcie_ipc_client_event_get(uint32_t index, struct xnvme_dev_event *event);

/** Undo the registrations, unmap the heap, and close the connection */
void
xnvme_be_upcie_ipc_client_disconnect(void);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_IPC_CLIENT_H */
