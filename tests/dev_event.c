// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * The events of a controller: xnvme_dev_event_fd() and xnvme_dev_event_get()
 *
 * 'none' takes the events that wait, then expects none. 'temperature' sets the Temperature
 * Threshold below the Composite Temperature, which has the controller report a SMART / Health
 * critical warning; the test waits for the event on the descriptor and restores the threshold.
 * 'removed' waits for the removal of the controller, as when its device is unbound from vfio-pci.
 * 'server-gone' waits until the server of a client stops, then expects -ENXIO for a read on a
 * queue and on the sync path, and xnvme_buf_unregister() to succeed, as the server took back its
 * mappings. 'reconnect' waits until the server of a client stops, closes the device, opens it
 * again once a server serves it, and reads on the sync path and on a queue.
 */
#include <errno.h>
#include <libxnvme.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define EVENT_TIMEOUT_MS 10000
#define REMOVAL_TIMEOUT_MS 120000

static int
get_features(struct xnvme_dev *dev, uint8_t fid, uint32_t *cdw0)
{
	struct xnvme_cmd_prep_adm_get_features_args args = {.fid = fid};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_get_features(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("Get Features", err ? err : -EIO);
		return err ? err : -EIO;
	}
	*cdw0 = ctx.cpl.dw0;

	return 0;
}

static int
set_features(struct xnvme_dev *dev, uint8_t fid, uint32_t cdw11)
{
	struct xnvme_cmd_prep_adm_set_features_args args = {.fid = fid, .cdw11 = cdw11};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_set_features(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("Set Features", err ? err : -EIO);
		return err ? err : -EIO;
	}

	return 0;
}

/**
 * The Composite Temperature, in Kelvin, and the Critical Warning, from the SMART / Health
 * Information log page, read with Retain Asynchronous Event set
 */
static int
smart_read(struct xnvme_dev *dev, uint16_t *kelvin, uint8_t *cw)
{
	struct xnvme_cmd_prep_adm_get_log_page_args args = {
		.nsid = 0xFFFFFFFF,
		.rae = 1,
		.lid = XNVME_SPEC_BASE_LID_SMART_HEALTH_INFORMATION,
		.numd = sizeof(struct xnvme_spec_base_log_smart_health_information) / 4 - 1,
	};
	struct xnvme_cmd_ctx ctx = {0};
	struct xnvme_spec_base_log_smart_health_information *log;
	int err;

	log = xnvme_buf_alloc(dev, sizeof(*log));
	if (!log) {
		return -errno;
	}
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_get_log_page(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, log, sizeof(*log), NULL, 0);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("Get Log Page", err ? err : -EIO);
		err = err ? err : -EIO;
	} else {
		struct xnvme_spec_base_log_smart_health_information host;

		/* The buffer is device memory on the backends of GPU runtimes */
		xnvme_buf_memcpy(&host, log, sizeof(host));
		*kelvin = host.ctemp;
		*cw = host.cw;
	}
	xnvme_buf_free(dev, log);

	return err;
}

/** Wait on `fd` for an event and take it; -ETIMEDOUT when none came in `timeout_ms` */
static int
event_wait(struct xnvme_dev *dev, int fd, struct xnvme_dev_event *ev, long timeout_ms)
{
	struct timespec t0, now;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		long elapsed_ms;
		int err;

		err = xnvme_dev_event_get(dev, ev);
		if (err != -EAGAIN) {
			return err;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		elapsed_ms =
			(now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
		if (elapsed_ms >= timeout_ms) {
			return -ETIMEDOUT;
		}
		if (poll(&pfd, 1, (int)(timeout_ms - elapsed_ms)) < 0) {
			return -errno;
		}
	}
}

static int
sub_none(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const char *be = xnvme_dev_get_opts(dev)->be;
	struct xnvme_dev_event ev;
	int want = (be && !strncmp(be, "upcie", strlen("upcie"))) ? -EAGAIN : -ENOSYS;
	int err;

	/* An event the controller reported before the test is taken first */
	do {
		err = xnvme_dev_event_get(dev, &ev);
	} while (!err);
	if (err != want) {
		xnvme_cli_pinf("FAILED: xnvme_dev_event_get() returned %d, expected %d", err,
			       want);
		return -EIO;
	}
	xnvme_cli_pinf("no event: %d", err);

	return 0;
}

static int
sub_temperature(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_dev_event ev = {0};
	const struct xnvme_spec_base_log_smart_health_information *log = (const void *)ev.log;
	uint32_t threshold = 0;
	uint16_t kelvin = 0;
	uint8_t cw = 0;
	int fd, err, restore_err;

	fd = xnvme_dev_event_fd(dev);
	if (fd < 0) {
		xnvme_cli_perr("xnvme_dev_event_fd()", fd);
		return fd;
	}
	while (!xnvme_dev_event_get(dev, &ev)) {
		xnvme_cli_pinf("an earlier event: kind(%u) cdw0(0x%x)", ev.kind, ev.cdw0);
	}

	err = smart_read(dev, &kelvin, &cw);
	err = err ? err
		  : get_features(dev, XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD, &threshold);
	if (err) {
		return err;
	}
	xnvme_cli_pinf("temperature(%u K) threshold(%u K) cw(0x%x)", kelvin, threshold & 0xFFFF,
		       cw);
	if (kelvin < 2) {
		xnvme_cli_pinf("FAILED: Composite Temperature(%u) leaves no threshold below it",
			       kelvin);
		return -EIO;
	}

	/* Over Temperature Threshold of the Composite Temperature: THSEL and TMPSEL zero */
	err = set_features(dev, XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD, kelvin - 1U);
	if (!err) {
		err = event_wait(dev, fd, &ev, EVENT_TIMEOUT_MS);
	}
	if (err == -ETIMEDOUT) {
		uint16_t now = 0;

		smart_read(dev, &now, &cw);
		xnvme_cli_pinf("no event; temperature(%u K) cw(0x%x)", now, cw);
	}
	restore_err = set_features(
		dev, XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD,
		threshold & XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD_CDW11_TMPTH);
	if (err) {
		xnvme_cli_perr("waiting for the event", err);
		return err;
	}
	if (restore_err) {
		return restore_err;
	}

	xnvme_cli_pinf("event: kind(%u) cdw0(0x%x) log_nbytes(%u) cw(0x%x)", ev.kind, ev.cdw0,
		       ev.log_nbytes, log->cw);
	if ((ev.kind != XNVME_DEV_EVENT_ASYNC) ||
	    ((ev.cdw0 & XNVME_SPEC_ADMIN_ASYNCHRONOUS_EVENT_REQUEST_CQE_DW0_AET) !=
	     XNVME_SPEC_BASE_AET_SMART_HEALTH_STATUS) ||
	    (((ev.cdw0 & XNVME_SPEC_ADMIN_ASYNCHRONOUS_EVENT_REQUEST_CQE_DW0_LID) >> 16) !=
	     XNVME_SPEC_BASE_LID_SMART_HEALTH_INFORMATION) ||
	    (ev.log_nbytes != sizeof(*log)) || !log->cw) {
		xnvme_cli_pinf("FAILED: expected a SMART / Health event with its log page and a "
			       "critical warning");
		return -EIO;
	}

	return 0;
}

static int
sub_removed(struct xnvme_cli *cli)
{
	struct xnvme_cmd_prep_adm_get_features_args args = {.fid = 0x7};
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_dev_event ev = {0};
	struct xnvme_cmd_ctx ctx = {0};
	int fd, err;

	fd = xnvme_dev_event_fd(dev);
	if (fd < 0) {
		xnvme_cli_perr("xnvme_dev_event_fd()", fd);
		return fd;
	}
	xnvme_cli_pinf("waiting for the removal");

	do {
		err = event_wait(dev, fd, &ev, REMOVAL_TIMEOUT_MS);
	} while (!err && (ev.kind != XNVME_DEV_EVENT_REMOVED));
	if (err) {
		xnvme_cli_perr("waiting for the removal", err);
		return err;
	}
	xnvme_cli_pinf("event: kind(%u)", ev.kind);

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_get_features(&ctx.cmd, &args);
	err = err ? err : xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	if (!err && !xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: an admin command to the removed controller completed");
		return -EIO;
	}
	xnvme_cli_pinf("an admin command to the removed controller: err(%d)", err);

	return 0;
}

/* Read LBA 0 through `ctx`, on a queue or the sync path */
static int
read_lba0(struct xnvme_dev *dev, struct xnvme_cmd_ctx *ctx, void *buf)
{
	struct xnvme_cmd_prep_nvm_read_args args = {
		.nsid = xnvme_dev_get_nsid(dev),
		.slba = 0,
		.nlb = 0,
	};
	int err;

	err = xnvme_cmd_prep_nvm_read(&ctx->cmd, &args);
	if (err) {
		return err;
	}

	return xnvme_cmd_pass(ctx, buf, xnvme_dev_get_geo(dev)->lba_nbytes, NULL, 0);
}

/** Wait until xnvme_dev_event_get() says the server of `dev` went */
static int
server_gone_wait(struct xnvme_dev *dev)
{
	struct xnvme_dev_event ev = {0};
	int err, waited_ms = 0;

	xnvme_cli_pinf("waiting for the server to go");
	do {
		err = xnvme_dev_event_get(dev, &ev);
		if ((err == -EAGAIN) || !err) {
			usleep(100 * 1000);
			waited_ms += 100;
		}
	} while (((err == -EAGAIN) || !err) && (waited_ms < REMOVAL_TIMEOUT_MS));
	if (err != -ENOTCONN) {
		xnvme_cli_pinf("FAILED: waiting for the server to go; err(%d)", err);
		return err ? err : -ETIMEDOUT;
	}
	xnvme_cli_pinf("the server went");

	return 0;
}

static int
sub_server_gone(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_queue *queue = NULL;
	struct xnvme_cmd_ctx *qctx = NULL;
	struct xnvme_cmd_ctx ctx = {0};
	void *host = NULL, *buf = NULL;
	int err;

	host = xnvme_buf_virt_alloc(4096, 4096);
	buf = xnvme_buf_alloc(dev, xnvme_dev_get_geo(dev)->lba_nbytes);
	if (!host || !buf) {
		err = -ENOMEM;
		xnvme_cli_perr("allocating the buffers", err);
		goto exit;
	}
	err = xnvme_buf_register(dev, host, 4096);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	err = xnvme_queue_init(dev, 2, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_init()", err);
		goto exit;
	}
	/* The sync path creates its queue on the first command */
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = read_lba0(dev, &ctx, buf);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: a read on the sync path; err(%d)", err);
		err = err ? err : -EIO;
		goto exit;
	}
	err = server_gone_wait(dev);
	if (err) {
		goto exit;
	}

	qctx = xnvme_queue_get_cmd_ctx(queue);
	err = read_lba0(dev, qctx, buf);
	xnvme_queue_put_cmd_ctx(queue, qctx);
	if (err != -ENXIO) {
		xnvme_cli_pinf("FAILED: a read on a queue returned %d, expected -ENXIO", err);
		err = -EIO;
		goto exit;
	}

	err = xnvme_buf_unregister(dev, host);
	if (err) {
		xnvme_cli_pinf("FAILED: xnvme_buf_unregister() returned %d, expected 0", err);
		err = -EIO;
		goto exit;
	}
	xnvme_buf_virt_free(host);
	host = NULL;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = read_lba0(dev, &ctx, buf);
	if (err != -ENXIO) {
		xnvme_cli_pinf("FAILED: a read on the sync path returned %d, expected -ENXIO",
			       err);
		err = -EIO;
		goto exit;
	}
	xnvme_cli_pinf("reads return -ENXIO and the registration is dropped");
	err = 0;

exit:
	if (queue) {
		xnvme_queue_term(queue);
	}
	xnvme_buf_free(dev, buf);
	if (host) {
		xnvme_buf_virt_free(host);
	}

	return err;
}

static void
cb_read(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	int *status = cb_arg;

	*status = xnvme_cmd_ctx_cpl_status(ctx) ? -EIO : 0;
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

static int
sub_reconnect(struct xnvme_cli *cli)
{
	struct xnvme_queue *queue = NULL;
	struct xnvme_cmd_ctx *qctx = NULL;
	struct xnvme_cmd_ctx ctx = {0};
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	int err, status = -EINPROGRESS, waited_ms = 0;
	void *buf = NULL;

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}
	err = server_gone_wait(cli->args.dev);
	if (err) {
		return err;
	}
	xnvme_dev_close(cli->args.dev);
	cli->args.dev = NULL;

	xnvme_cli_pinf("waiting for the server to come back");
	do {
		err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
		if (err) {
			usleep(500 * 1000);
			waited_ms += 500;
		}
	} while (err && (waited_ms < REMOVAL_TIMEOUT_MS));
	if (err) {
		xnvme_cli_pinf("FAILED: opening the device again; err(%d)", err);
		return err;
	}
	cli->args.dev = dev;

	buf = xnvme_buf_alloc(dev, xnvme_dev_get_geo(dev)->lba_nbytes);
	if (!buf) {
		err = -ENOMEM;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = read_lba0(dev, &ctx, buf);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_pinf("FAILED: a read on the sync path after reconnecting; err(%d)", err);
		err = err ? err : -EIO;
		goto exit;
	}

	err = xnvme_queue_init(dev, 2, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_queue_init()", err);
		goto exit;
	}
	xnvme_queue_set_cb(queue, cb_read, &status);
	qctx = xnvme_queue_get_cmd_ctx(queue);
	err = read_lba0(dev, qctx, buf);
	if (err) {
		xnvme_queue_put_cmd_ctx(queue, qctx);
		xnvme_cli_pinf("FAILED: submitting a read on a queue after reconnecting; err(%d)",
			       err);
		goto exit;
	}
	err = xnvme_queue_drain(queue);
	if ((err < 0) || status) {
		xnvme_cli_pinf("FAILED: a read on a queue after reconnecting; err(%d) status(%d)",
			       err, status);
		err = (err < 0) ? err : -EIO;
		goto exit;
	}
	xnvme_cli_pinf("reads after reconnecting complete");
	err = 0;

exit:
	if (queue) {
		xnvme_queue_term(queue);
	}
	xnvme_buf_free(dev, buf);

	return err;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"none",
		"Take the events that wait, then expect none",
		"Take the events that wait; then xnvme_dev_event_get() returns -EAGAIN on the "
		"upcie, upcie-cuda and upcie-hip backends, and -ENOSYS on a backend without "
		"events",
		sub_none,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"temperature",
		"Wait for the SMART / Health event of a Temperature Threshold below the "
		"temperature",
		"Set the Temperature Threshold below the Composite Temperature, wait on the "
		"descriptor of xnvme_dev_event_fd() for the event, check it with "
		"xnvme_dev_event_get(), and restore the threshold",
		sub_temperature,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"removed",
		"Wait for the removal of the controller",
		"Wait on the descriptor of xnvme_dev_event_fd() for XNVME_DEV_EVENT_REMOVED, as "
		"when "
		"the device is unbound from its driver, then check that an admin command fails",
		sub_removed,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"server-gone",
		"Wait for the server to go, then expect -ENXIO for reads",
		"Register a buffer and create a queue as a client of a server, wait until "
		"xnvme_dev_event_get() returns -ENOTCONN, then expect -ENXIO for a read on the "
		"queue and on the sync path, and xnvme_buf_unregister() to succeed",
		sub_server_gone,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
	{
		"reconnect",
		"Wait for the server to go, open the device again, then read",
		"As a client of a server, wait until xnvme_dev_event_get() returns -ENOTCONN, "
		"close the device, open it again until a server serves it, then read on the "
		"sync path and on a queue",
		sub_reconnect,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test the events of a controller",
	.descr_short = "Test the events of a controller",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
