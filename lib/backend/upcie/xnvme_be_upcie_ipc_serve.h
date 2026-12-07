// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_IPC_SERVE_H
#define __INTERNAL_XNVME_BE_UPCIE_IPC_SERVE_H
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <poll.h>

/**
 * Where a server of the given identifier listens for clients of the uPCIe device server protocol
 */
void
xnvme_be_upcie_ipc_serve_path(uint32_t homi_id, char *path, size_t nbytes);

/**
 * Serve the controllers `devs` over the uPCIe device server protocol, beside nvme_cplane
 *
 * The controllers are served in the order given, so a device index names the same controller
 * as in nvme_cplane. Clients share the heap, which `desc_offset` describes.
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_ipc_serve_start(struct xnvme_dev **devs, int ndevs, uint32_t homi_id,
			       uint64_t desc_offset);

/**
 * Fill `pfds` with up to `max` descriptors to poll
 *
 * @return The number filled; 0 when the listener is not started
 */
int
xnvme_be_upcie_ipc_serve_pollfds(struct pollfd *pfds, int max);

/**
 * Answer what is ready on `fd`, one of those xnvme_be_upcie_ipc_serve_pollfds() gave
 */
void
xnvme_be_upcie_ipc_serve_step(int fd, short revents);

/**
 * What the clients of the protocol hold: the clients, those attached to controller `dev_index`,
 * and their I/O queue pairs on it; observers are not counted, and all are 0 when not started
 */
void
xnvme_be_upcie_ipc_serve_counts(uint32_t dev_index, uint32_t *nclients, uint32_t *nclients_ctrlr,
				uint32_t *nqpairs);

/**
 * Disconnect every client, release what they held, and stop listening
 */
void
xnvme_be_upcie_ipc_serve_stop(void);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_IPC_SERVE_H */
