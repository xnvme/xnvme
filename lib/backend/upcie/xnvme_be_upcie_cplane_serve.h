// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_H
#define __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_H
#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve_conn.h>
#include <xnvme_be_upcie_cplane_share.h>

/**
 * Connections one server holds at once; one per client process
 */
#define XNVME_BE_UPCIE_CPLANE_SERVE_CONNS_MAX 64

/**
 * Controllers one server serves; a connection tracks them a bit apiece
 */
#define XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX XNVME_CPLANE_MAX_CTRLRS
XNVME_STATIC_ASSERT(XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX <= 64,
		    "XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX exceeds the connection bitmaps")

/**
 * Work for a controller's thread: an nvme_cplane connection's request, or `fn`
 */
struct xnvme_be_upcie_cplane_serve_work {
	struct xnvme_be_upcie_cplane_serve_conn *conn; ///< NULL for `fn`
	void (*fn)(void *arg, struct xnvme_dev *dev);  ///< Run on the thread with no lock held
	void *arg;
};

/**
 * Work one controller's thread holds at once: a request per nvme_cplane connection, and one
 * item per upcie_ipc connection, which has one command or one release owed at a time
 */
#define XNVME_BE_UPCIE_CPLANE_SERVE_WORK_MAX \
	(XNVME_BE_UPCIE_CPLANE_SERVE_CONNS_MAX + UPCIE_SERVER_CONNS_MAX)

/**
 * A controller's thread, and the work waiting on it
 *
 * The one thread per controller is what serialises the requests that reach
 * that controller's admin queue.
 */
struct xnvme_be_upcie_cplane_serve_admin {
	pthread_t tid;
	pthread_mutex_t lock; ///< Guards `queue`, `nqueued` and `stop`
	pthread_cond_t cond;
	struct xnvme_be_upcie_cplane_serve_work queue[XNVME_BE_UPCIE_CPLANE_SERVE_WORK_MAX];
	int nqueued;
	int stop;
	int started;
	int devidx;
};

/**
 * Everything one server holds; one server per process
 *
 * `wake` is a pipe a controller's thread writes when it has answered, so the
 * reader looks at the connection again without waiting out its poll.
 */
extern struct xnvme_be_upcie_cplane_serve_state {
	struct xnvme_dev **devs;
	const struct xnvme_be_upcie_cplane_share *shares;
	int ndevs;

	struct xnvme_be_upcie_cplane_serve_conn conns[XNVME_BE_UPCIE_CPLANE_SERVE_CONNS_MAX];
	struct xnvme_be_upcie_cplane_serve_admin admin[XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX];

	int wake[2]; ///< Read and write end of the reader's wake-up pipe
	int running; ///< Whether a server runs in this process
} g_upcie_cplane_serve;

/**
 * Guards the connection table
 *
 * Taken outside xnvme_lock(), never inside it. It is not xnvme_lock() itself,
 * since that is held for as long as an admin command runs, and the reader takes
 * this for every request.
 */
extern pthread_mutex_t g_upcie_cplane_serve_lock;

/**
 * Run `fn(arg, dev)` on the thread of controller `devidx`, after the work queued before it
 *
 * @return 0 on success, -ENODEV for a controller the server does not serve, -ENOSPC when the
 *         thread holds as much work as it can
 */
int
xnvme_be_upcie_cplane_serve_post(int devidx, void (*fn)(void *arg, struct xnvme_dev *dev),
				 void *arg);

/**
 * Run an admin command on the admin queue of `ctrl`; the caller serialises the admin queue
 *
 * @return 0 when the command completed, its status in `cpl`; negative errno when it did not
 */
int
xnvme_be_upcie_ctrl_admin_sync(struct nvme_controller *ctrl, void *cmd, void *cpl);

/**
 * Run an admin command on the admin queue of `dev`, under xnvme_lock()
 *
 * @return 0 when the command completed, its status in `cpl`; negative errno when it did not
 */
int
xnvme_be_upcie_cplane_serve_admin_cmd(struct xnvme_dev *dev, void *cmd, void *cpl);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_H */
