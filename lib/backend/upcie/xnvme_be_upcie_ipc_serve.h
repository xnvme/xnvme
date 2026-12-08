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
#include <xnvme_be_upcie.h>

/**
 * Where a server of the given identifier listens for clients of the uPCIe device server protocol
 */
void
xnvme_be_upcie_ipc_serve_path(uint32_t homi_id, char *path, size_t nbytes);

/**
 * Serve the controllers `devs` over the uPCIe device server protocol, at the socket of
 * xnvme_be_upcie_ipc_serve_path()
 *
 * The controllers are served in the order given, so device index i names devs[i]. Clients share
 * the heap, which the server describes in the heap.
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_ipc_serve_start(struct xnvme_dev **devs, int ndevs, uint32_t homi_id);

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
 * Serve the controllers of this process's own clients: no socket and no controller threads
 *
 * The heap and the address space must be up. Add controllers with
 * xnvme_be_upcie_ipc_serve_ctrlr_add() and connect with xnvme_be_upcie_ipc_serve_connect_local().
 *
 * @return 0 on success, -EBUSY when a server runs, negative errno on error
 */
int
xnvme_be_upcie_ipc_serve_local_start(void);

/**
 * Serve `ctrl`, opened by this process, under the lowest free device index
 *
 * @return The device index, negative errno on error
 */
int
xnvme_be_upcie_ipc_serve_ctrlr_add(struct nvme_controller *ctrl, const char *uri);

/**
 * Stop serving the controller at `dev_index`; the caller shuts it down first and closes it after
 *
 * @return 0 on success, -EBUSY while a client holds queue pairs on it, -ENODEV for an index
 *         without a controller
 */
int
xnvme_be_upcie_ipc_serve_ctrlr_remove(uint32_t dev_index);

/**
 * Connect `conn` to the server of xnvme_be_upcie_ipc_serve_local_start(); its requests step it
 *
 * @return 0 on success, -ENOTCONN when no such server runs, negative errno on error
 */
int
xnvme_be_upcie_ipc_serve_connect_local(struct upcie_ipc_conn *conn);

/** Close `conn` and step the server so that it releases what the connection held */
void
xnvme_be_upcie_ipc_serve_disconnect_local(struct upcie_ipc_conn *conn);

/**
 * Take what the admin queue of the controller at `dev_index` completed while no command was in
 * flight, and handle an asynchronous event; on the controller's thread, while it has no work
 */
void
xnvme_be_upcie_ipc_serve_idle(uint32_t dev_index);

/**
 * Take what the admin queues completed while no command was in flight, and send the clients the
 * asynchronous events; for the server of xnvme_be_upcie_ipc_serve_local_start(), which has no
 * controller threads to do so
 */
void
xnvme_be_upcie_ipc_serve_poll(void);

/**
 * Disconnect every client, release what they held, and stop listening
 */
void
xnvme_be_upcie_ipc_serve_stop(void);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_IPC_SERVE_H */
