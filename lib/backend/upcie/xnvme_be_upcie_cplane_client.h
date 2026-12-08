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
 * Connect to the server of `cplane_id` and map the heap and the BAR0 of `bdf` into `ctrlr`, as
 * xnvme_be_upcie_ipc_client_init_connection()
 *
 * @param bdf The controller wanted
 * @param ctrlr Filled on success, or NULL to attach `bdf` and map the heap alone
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
 * Close the connection to the server, which releases what this process held
 */
void
xnvme_be_upcie_cplane_disconnect(void);

int
xnvme_be_upcie_cplane_free_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid);

/**
 * Have the server create an I/O queue pair of `depth` entries on `ctrlr`, and map it into `qpair`
 *
 * @return 0 on success, with the count of xnvme_be_upcie_ipc_client_qpair_alloc() in `lost`
 * unless it is NULL, negative errno on error
 */
int
xnvme_be_upcie_cplane_alloc_qpair(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				  uint16_t depth, uint32_t *lost);

/**
 * As xnvme_be_upcie_cplane_alloc_qpair(), with the SQ at `sq` and the CQ at `cq`, NULL for the
 * heap; `qpair` points at the stand-ins in the heap, which the caller replaces
 *
 * @return 0 on success, negative errno as xnvme_be_upcie_ipc_client_qpair_alloc_at()
 */
int
xnvme_be_upcie_cplane_alloc_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				     uint16_t depth, const void *sq, const void *cq,
				     uint32_t *lost);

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
 * Allocate `nbytes` of the server's heap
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
 * on them. Once the connection says the server is gone and the command timeout has passed,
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
 * The I/O queue for synchronous commands on `ctrlr`; a client asks for it on first use, and again
 * after a reset of the controller took it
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
