// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_CPLANE_CLIENT_H
#define __INTERNAL_XNVME_BE_UPCIE_CPLANE_CLIENT_H
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>

/**
 * Write the socket path clients of `cplane_id` connect to into `path`
 */
void
xnvme_be_upcie_cplane_socket_path(uint32_t cplane_id, char *path, size_t nbytes);

/**
 * Connect to the server at `path`
 *
 * @return A connected socket the caller closes, -ENOENT when nobody serves
 * `path`, or another negative errno
 */
int
xnvme_be_upcie_cplane_connect(const char *path);

/**
 * Check that the process at the other end of `sock` runs as this user
 *
 * The socket is the whole boundary: a server submits what a client sends, and a
 * client maps what a server hands over, so either side refuses a peer of
 * another user.
 *
 * @param sock A connected socket
 * @param root_ok Non-zero to accept a peer running as root as well
 *
 * @return 0 when the peer may be trusted, -EPERM when it runs as another user,
 * or another negative errno
 */
int
xnvme_be_upcie_cplane_peer_check(int sock, int root_ok);

/**
 * Ask the server on `sock` about the controller at `index`; the reply lands in `msg`
 *
 * @return 0 on success, the server's result when it refused (-ERANGE past the
 * last controller), negative errno on error
 */
int
xnvme_be_upcie_cplane_ask_status(int sock, uint32_t index, struct nvme_cplane_msg *msg);

/**
 * Connect to the runtime of `cplane_id` and map the heap and the BAR0 of `bdf` into `ctrlr`
 *
 * @param bdf The controller wanted, or NULL to map the heap alone
 * @param ctrlr Filled when `bdf` is given
 *
 * @return 0 on success, -ENOENT when nobody serves `cplane_id`, -ENODEV when the
 * server does not hold `bdf`, another negative errno on error
 */
int
xnvme_be_upcie_cplane_init_connection(uint32_t cplane_id, const char *bdf,
				      struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Build `ctrlr->ctrl` from the base and BAR0 mapping xnvme_be_upcie_cplane_init_connection() set
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_ctrlr_from_base(struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Unmap the heap and close the runtime's socket, which releases what this process held
 */
void
xnvme_be_upcie_cplane_disconnect(void);

int
xnvme_be_upcie_cplane_register_client_mem(struct xnvme_be_upcie_ctrlr *ctrlr, int dmabuf_fd,
					  uint64_t nbytes, uint32_t page_size,
					  const struct hostmem_shared_desc **desc_out,
					  uint64_t *offset_out);

int
xnvme_be_upcie_cplane_unregister_client_mem(struct xnvme_be_upcie_ctrlr *ctrlr, uint64_t offset);

/**
 * Allocate a queue pair in memory registered with the server at `desc_offset`; `qpair` is NULL
 * for an external queue, which `qid` alone names; either offset may be NVME_CPLANE_QUEUE_IN_HEAP
 */
int
xnvme_be_upcie_cplane_alloc_qpair_reg(struct xnvme_be_upcie_ctrlr *ctrlr, uint64_t desc_offset,
				      uint64_t sq_offset, uint64_t cq_offset, uint16_t depth,
				      struct nvme_qpair *qpair, uint32_t *qid);

int
xnvme_be_upcie_cplane_free_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid);

/**
 * Have the server create an I/O queue pair of `depth` entries on `ctrlr`, and map it into `qpair`
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_alloc_qpair(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				  uint16_t depth);

/**
 * As xnvme_be_upcie_cplane_alloc_qpair(), with the SQ at `sq` and the CQ at `cq`, NULL for the
 * heap; `qpair` points at the stand-ins in the heap, which the caller replaces
 *
 * @return 0 on success, -ENOTSUP over nvme_cplane, negative errno as
 * xnvme_be_upcie_ipc_client_qpair_alloc_at()
 */
int
xnvme_be_upcie_cplane_alloc_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				     uint16_t depth, const void *sq, const void *cq);

/** `qpair` is released even when the server did not confirm the delete */
int
xnvme_be_upcie_cplane_free_qpair(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair);

/**
 * The xnvme_be_upcie_sync_cmd_admin() of a client: the server submits the command
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_sync_cmd_admin(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes);

/**
 * Allocate `nbytes` of the server's heap through the socket of `ctrlr`
 *
 * @return The buffer on success, NULL with errno set on error
 */
void *
xnvme_be_upcie_cplane_buf_alloc(struct xnvme_be_upcie_ctrlr *ctrlr, size_t nbytes, uint64_t *phys);

/**
 * Free a buffer from xnvme_be_upcie_cplane_buf_alloc()
 */
void
xnvme_be_upcie_cplane_buf_free(struct xnvme_be_upcie_ctrlr *ctrlr, void *buf);

/**
 * What a client's poke that reaped nothing does
 *
 * A server shutting down deletes its clients' queues without completing what is in flight
 * on them. Once the socket says the server is gone and the command timeout has passed,
 * this completes those commands as aborted, so a caller draining the queue returns.
 *
 * @return How many commands it completed
 */
int
xnvme_be_upcie_cplane_queue_poke_idle(struct xnvme_queue_upcie *upcie_queue);

/**
 * Reap variant of xnvme_be_upcie_cplane_queue_poke_idle(): stores the commands it completes as
 * aborted in 'completions', at most 'max' of them, and how many in 'ncompleted', which it leaves
 * as it is when it completes none
 *
 * @return 0 while the server is there or the command timeout has not passed since it went;
 * -ENXIO with the commands it completed as aborted, as the queue has no controller any more
 */
int
xnvme_be_upcie_cplane_queue_reap_idle(struct xnvme_queue_upcie *upcie_queue,
				      struct xnvme_cmd_ctx **completions, uint32_t max,
				      uint32_t *ncompleted);

/**
 * The I/O queue for synchronous commands on `ctrlr`; a client asks for it on first use
 *
 * @return The queue on success, NULL with errno set on error
 */
struct nvme_qpair *
xnvme_be_upcie_ctrlr_ioq(struct xnvme_be_upcie_ctrlr *ctrlr);

/**
 * Free the scratch of xnvme_be_upcie_ctrlr_admin_prp(), when there is one
 */
void
xnvme_be_upcie_ctrlr_admin_prp_release(struct xnvme_be_upcie_ctrlr *ctrlr);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_CPLANE_CLIENT_H */
