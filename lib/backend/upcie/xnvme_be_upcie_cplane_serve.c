// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The server: the thread that calls xnvme_cplane_serve() runs the upcie_ipc listener of
 * xnvme_be_upcie_ipc_serve.c, and one thread per controller runs what reaches the controller.
 */
#include <errno.h>

#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <time.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <xnvme_be_state.h>

struct xnvme_be_upcie_cplane_serve_state g_upcie_cplane_serve;

int
xnvme_be_upcie_cplane_serve_post(int devidx, void (*fn)(void *arg, struct xnvme_dev *dev),
				 void *arg)
{
	struct xnvme_be_upcie_cplane_serve_admin *admin;
	int err = 0;

	if ((devidx < 0) || (devidx >= g_upcie_cplane_serve.ndevs) || !fn) {
		return -ENODEV;
	}
	admin = &g_upcie_cplane_serve.admin[devidx];

	pthread_mutex_lock(&admin->lock);
	if (admin->nqueued == XNVME_BE_UPCIE_CPLANE_SERVE_WORK_MAX) {
		err = -ENOSPC;
	} else {
		admin->queue[admin->nqueued++] =
			(struct xnvme_be_upcie_cplane_serve_work){.fn = fn, .arg = arg};
		pthread_cond_signal(&admin->cond);
	}
	pthread_mutex_unlock(&admin->lock);

	return err;
}

int
xnvme_be_upcie_ctrl_admin_sync(struct nvme_controller *ctrl, void *cmd, void *cpl)
{
	int err;

	if (!ctrl || !cmd || !cpl) {
		return -EINVAL;
	}

	err = nvme_qpair_submit_sync(&ctrl->aq, cmd, ctrl->base.admin_timeout_ms, cpl);

	/* A refused command completed, and the status says so; not an error here */
	if ((err == -EIO) && (((struct nvme_completion *)cpl)->status & 0x1FE)) {
		return 0;
	}

	return err;
}

/* How long a controller's thread waits for work before it polls the admin queue */
#define CPLANE_SERVE_IDLE_MS 100

/* Wait for work, polling the admin queue every CPLANE_SERVE_IDLE_MS meanwhile; with admin->lock */
static void
cplane_serve_admin_wait(struct xnvme_be_upcie_cplane_serve_admin *admin)
{
	while (!admin->nqueued && !admin->stop) {
		struct timespec deadline;

		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_nsec += CPLANE_SERVE_IDLE_MS * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec += 1;
			deadline.tv_nsec -= 1000000000L;
		}
		if ((pthread_cond_timedwait(&admin->cond, &admin->lock, &deadline) != ETIMEDOUT) ||
		    admin->nqueued || admin->stop || !admin->idle_on) {
			continue;
		}
		admin->in_idle = 1;
		pthread_mutex_unlock(&admin->lock);
		xnvme_be_upcie_ipc_serve_idle((uint32_t)admin->devidx);
		pthread_mutex_lock(&admin->lock);
		admin->in_idle = 0;
		pthread_cond_broadcast(&admin->cond);
	}
}

static void *
cplane_serve_admin_main(void *arg)
{
	struct xnvme_be_upcie_cplane_serve_admin *admin = arg;
	struct xnvme_dev *dev = g_upcie_cplane_serve.devs[admin->devidx];

	for (;;) {
		struct xnvme_be_upcie_cplane_serve_work work;

		pthread_mutex_lock(&admin->lock);
		cplane_serve_admin_wait(admin);
		if (!admin->nqueued && admin->stop) {
			pthread_mutex_unlock(&admin->lock);
			break;
		}
		work = admin->queue[0];
		memmove(&admin->queue[0], &admin->queue[1],
			sizeof(admin->queue[0]) * (size_t)(--admin->nqueued));
		pthread_mutex_unlock(&admin->lock);

		work.fn(work.arg, dev);
	}

	return NULL;
}

/* Start the thread of every controller; those started are stopped by _admin_stop() */
static int
cplane_serve_admin_start(void)
{
	for (int i = 0; i < g_upcie_cplane_serve.ndevs; ++i) {
		struct xnvme_be_upcie_cplane_serve_admin *admin = &g_upcie_cplane_serve.admin[i];
		int err;

		admin->devidx = i;
		pthread_mutex_init(&admin->lock, NULL);
		pthread_cond_init(&admin->cond, NULL);
		err = -pthread_create(&admin->tid, NULL, cplane_serve_admin_main, admin);
		if (err) {
			XNVME_DEBUG("FAILED: pthread_create(admin %d); err(%d)", i, err);
			pthread_mutex_destroy(&admin->lock);
			pthread_cond_destroy(&admin->cond);
			return err;
		}
		admin->started = 1;
	}

	return 0;
}

/*
 * Have the controllers' threads poll their admin queues while they have no work, or stop it and
 * wait for a poll in progress, before the server stops
 */
static void
cplane_serve_admin_idle(int on)
{
	for (int i = 0; i < g_upcie_cplane_serve.ndevs; ++i) {
		struct xnvme_be_upcie_cplane_serve_admin *admin = &g_upcie_cplane_serve.admin[i];

		if (!admin->started) {
			continue;
		}
		pthread_mutex_lock(&admin->lock);
		admin->idle_on = on;
		while (!on && admin->in_idle) {
			pthread_cond_wait(&admin->cond, &admin->lock);
		}
		pthread_mutex_unlock(&admin->lock);
	}
}

static void
cplane_serve_admin_stop(void)
{
	for (int i = 0; i < g_upcie_cplane_serve.ndevs; ++i) {
		struct xnvme_be_upcie_cplane_serve_admin *admin = &g_upcie_cplane_serve.admin[i];

		if (!admin->started) {
			continue;
		}
		pthread_mutex_lock(&admin->lock);
		admin->stop = 1;
		pthread_cond_signal(&admin->cond);
		pthread_mutex_unlock(&admin->lock);
		pthread_join(admin->tid, NULL);
		pthread_mutex_destroy(&admin->lock);
		pthread_cond_destroy(&admin->cond);
		admin->started = 0;
	}
}

/* Wait for connections and requests, and answer what arrived */
static int
cplane_serve_poll(void)
{
	/* The wake pipe, the listening socket, each device's request and error eventfds */
	struct pollfd pfds[2 + 2 * XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX + UPCIE_SERVER_CONNS_MAX];
	int npfds;

	npfds = xnvme_be_upcie_ipc_serve_pollfds(pfds, (int)(sizeof(pfds) / sizeof(pfds[0])));

	/* The timeout is what lets the caller notice its stop flag */
	if (poll(pfds, (nfds_t)npfds, 1000) < 0) {
		return (errno == EINTR) ? 0 : -errno;
	}

	for (int i = 0; i < npfds; ++i) {
		if (pfds[i].revents) {
			xnvme_be_upcie_ipc_serve_step(pfds[i].fd, pfds[i].revents);
		}
	}

	return 0;
}

int
xnvme_cplane_serve(struct xnvme_dev **devs, int ndevs, uint32_t cplane_id,
		   volatile sig_atomic_t *stop, xnvme_cplane_ready_cb ready, void *ready_arg)
{
	int err = 0;

	if (!devs || (ndevs < 1) || !stop) {
		return -EINVAL;
	}
	if (g_upcie_cplane_serve.running) {
		XNVME_DEBUG("FAILED: this process is already serving");
		return -EBUSY;
	}
	if (ndevs > XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX) {
		/* Not -ENOSYS, which tells the caller to hold the devices without serving */
		XNVME_DEBUG("FAILED: serving %d devices; the cap is %d", ndevs,
			    XNVME_BE_UPCIE_CPLANE_SERVE_DEVS_MAX);
		return -EOPNOTSUPP;
	}

	/* The prefix covers upcie-cuda and upcie-hip */
	if (strncmp(devs[0]->be.attr.name, "upcie", 5)) {
		XNVME_DEBUG("FAILED: serving is uPCIe's; be(%s) has its own arrangement",
			    devs[0]->be.attr.name);
		return -ENOSYS;
	}

	memset(&g_upcie_cplane_serve, 0, sizeof(g_upcie_cplane_serve));
	g_upcie_cplane_serve.running = 1;
	g_upcie_cplane_serve.devs = devs;
	g_upcie_cplane_serve.ndevs = ndevs;

	err = cplane_serve_admin_start();
	if (err) {
		goto exit;
	}

	err = xnvme_be_upcie_ipc_serve_start(devs, ndevs, cplane_id);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_ipc_serve_start(); err(%d)", err);
		goto exit;
	}

	cplane_serve_admin_idle(1);

	if (ready) {
		ready(ready_arg);
	}

	while (!*stop && !err) {
		err = cplane_serve_poll();
	}

exit:
	cplane_serve_admin_idle(0);
	/* Waits for the releases owed to the controllers' threads, so before they stop */
	xnvme_be_upcie_ipc_serve_stop();
	cplane_serve_admin_stop();

	g_upcie_cplane_serve.running = 0;

	return err;
}
#else
int
xnvme_cplane_serve(struct xnvme_dev **XNVME_UNUSED(devs), int XNVME_UNUSED(ndevs),
		   uint32_t XNVME_UNUSED(cplane_id), volatile sig_atomic_t *XNVME_UNUSED(stop),
		   xnvme_cplane_ready_cb XNVME_UNUSED(ready), void *XNVME_UNUSED(ready_arg))
{
	return -ENOSYS;
}
#endif
