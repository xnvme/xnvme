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

/**
 * Controllers one server serves
 */
#define XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX XNVME_CPLANE_MAX_CTRLRS

/**
 * Work for a controller's thread
 */
struct xnvme_be_upcie_cplane_serve_work {
	void (*fn)(void *arg, struct xnvme_dev *dev); ///< Run on the thread with no lock held
	void *arg;
};

/**
 * Work one controller's thread holds at once: an item per upcie_ipc connection, which has one
 * command or one release owed at a time
 */
#define XNVME_BE_UPCIE_CPLANE_SERVE_WORK_MAX UPCIE_SERVER_CONNS_MAX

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
	int idle_on; ///< Whether it calls xnvme_be_upcie_ipc_serve_idle() when it has no work
	int in_idle; ///< Whether it is in xnvme_be_upcie_ipc_serve_idle()
};

/**
 * Everything one server holds; one server per process
 */
extern struct xnvme_be_upcie_cplane_serve_state {
	struct xnvme_dev **devs;
	int ndevs;
	struct xnvme_be_upcie_cplane_serve_admin admin[XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX];
	int running; ///< Whether a server runs in this process
} g_upcie_cplane_serve;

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

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_H */
