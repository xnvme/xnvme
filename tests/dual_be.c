// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <libxnvme.h>
#ifdef XNVME_HIP_ENABLED
#include <hip/hip_runtime_api.h>
#include <libxnvme_hip.h>
#endif

static int
open_alt(struct xnvme_cli *cli, struct xnvme_dev **alt_dev)
{
	struct xnvme_opts opts = {0};
	const char *uri = cli->args.uri;
	int err;

	xnvme_opts_set_defaults(&opts);

	if (cli->args.alt_be) {
		snprintf(opts.be, sizeof(opts.be), "%s", cli->args.alt_be);
	}
	opts.nsid = cli->args.dev_nsid;
	opts.homi_id = cli->args.homi_id;

	err = xnvme_dev_open_uri(uri, &opts, alt_dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri(alt_dev)", err);
		return err;
	}

	return 0;
}

static int
sub_io_cmp(struct xnvme_cli *cli)
{
	struct xnvme_dev *alt_dev, *dev = cli->args.dev;
	const struct xnvme_geo *geo;
	struct xnvme_cmd_ctx ctx;
	void *write_buf = NULL, *read_buf = NULL;
	uint32_t iosize, nsid;
	uint16_t nlb;
	size_t diff = 0;
	int err;

	nsid = cli->args.dev_nsid;

	err = open_alt(cli, &alt_dev);
	if (err) {
		return err;
	}

	geo = xnvme_dev_get_geo(dev);
	if (!geo->lba_nbytes) {
		err = -EINVAL;
		xnvme_cli_perr("Error: LBA size == 0", err);
		goto exit;
	}

	iosize = geo->lba_nbytes;
	nlb = 0;

	write_buf = xnvme_buf_alloc(dev, iosize);
	if (!write_buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc(write)", err);
		goto exit;
	}

	err = xnvme_buf_fill(write_buf, iosize, "anum");
	if (err) {
		xnvme_cli_perr("xnvme_buf_fill(write)", err);
		goto exit;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	struct xnvme_cmd_prep_nvm_write_args wr = {
		.nsid = nsid,
		.nlb = nlb,
	};

	err = xnvme_cmd_prep_nvm_write(&ctx.cmd, &wr);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, write_buf,
				     (size_t)xnvme_dev_get_geo(ctx.dev)->lba_nbytes * (nlb + 1),
				     NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("write", err);
		xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
		err = err ? err : -EIO;
		goto exit;
	}

	read_buf = xnvme_buf_alloc(alt_dev, iosize);
	if (!read_buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc(read)", err);
		goto exit;
	}

	err = xnvme_buf_fill(read_buf, iosize, "zero");
	if (err) {
		xnvme_cli_perr("xnvme_buf_fill(read)", err);
		goto exit;
	}

	xnvme_dev_get_cmd_ctx(alt_dev, &ctx);
	struct xnvme_cmd_prep_nvm_read_args rd = {
		.nsid = nsid,
		.nlb = nlb,
	};

	err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &rd);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, read_buf,
				     (size_t)xnvme_dev_get_geo(ctx.dev)->lba_nbytes * (nlb + 1),
				     NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("read", err);
		xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
		err = err ? err : -EIO;
		goto exit;
	}

	err = xnvme_buf_diff(write_buf, read_buf, iosize, &diff);
	if (err) {
		xnvme_cli_perr("xnvme_buf_diff()", err);
		goto exit;
	}

	if (diff) {
		fprintf(stderr, "FAIL: %zu/%u bytes differ\n", diff, iosize);
		err = -EIO;
	} else {
		printf("PASS: %u bytes match\n", iosize);
	}

exit:
	xnvme_buf_free(dev, write_buf);
	xnvme_buf_free(alt_dev, read_buf);
	xnvme_dev_close(alt_dev);

	return err;
}

static int
sub_idfy_cmp(struct xnvme_cli *cli)
{
	struct xnvme_dev *alt_dev, *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx;
	struct xnvme_spec_base_identify_controller *idfy = NULL, *alt_idfy = NULL;
	size_t diff = 0;
	int err;

	err = open_alt(cli, &alt_dev);
	if (err) {
		return err;
	}

	idfy = xnvme_buf_alloc(dev, sizeof(*idfy));
	if (!idfy) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc(idfy)", err);
		goto exit;
	}
	xnvme_buf_clear(idfy, sizeof(*idfy));

	alt_idfy = xnvme_buf_alloc(alt_dev, sizeof(*alt_idfy));
	if (!alt_idfy) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc(alt_idfy)", err);
		goto exit;
	}
	xnvme_buf_clear(alt_idfy, sizeof(*alt_idfy));

	struct xnvme_cmd_prep_adm_identify_args id = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE,
	};

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &id);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, idfy, sizeof(*idfy), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("identify(--be)", err);
		xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
		err = err ? err : -EIO;
		goto exit;
	}

	xnvme_dev_get_cmd_ctx(alt_dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &id);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, alt_idfy, sizeof(*alt_idfy), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("identify(--alt-be)", err);
		xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
		err = err ? err : -EIO;
		goto exit;
	}

	err = xnvme_buf_diff(idfy, alt_idfy, sizeof(*idfy), &diff);
	if (err) {
		xnvme_cli_perr("xnvme_buf_diff()", err);
		goto exit;
	}

	if (diff) {
		fprintf(stderr, "FAIL: Identify responses differ by %zu bytes\n", diff);
		err = -EIO;
	} else {
		printf("PASS: Identify Controller responses match (%zu bytes)\n", sizeof(*idfy));
	}

exit:
	xnvme_buf_free(dev, idfy);
	xnvme_buf_free(alt_dev, alt_idfy);
	xnvme_dev_close(alt_dev);

	return err;
}

#ifdef XNVME_HIP_ENABLED
#define NQUEUES_MAX 1024

/**
 * Count the I/O queues that 'dev' can create, by creating them until one fails; returns -E2BIG
 * when NQUEUES_MAX queues are created, since the count then says nothing about a leaked queue
 */
static int
count_queues(struct xnvme_dev *dev, uint32_t *count)
{
	static struct xnvme_queue *queues[NQUEUES_MAX];
	uint32_t nqueues = 0;
	int err = 0;

	while (nqueues < NQUEUES_MAX) {
		err = xnvme_queue_init(dev, 4, 0, &queues[nqueues]);
		if (err) {
			break;
		}
		nqueues += 1;
	}
	for (uint32_t i = 0; i < nqueues; ++i) {
		xnvme_queue_term(queues[i]);
	}
	if (nqueues == NQUEUES_MAX) {
		xnvme_cli_perr("more than NQUEUES_MAX I/O queues", -E2BIG);
		return -E2BIG;
	}
	if (!nqueues) {
		xnvme_cli_perr("xnvme_queue_init()", err);
		return err ? err : -EIO;
	}
	*count = nqueues;

	return 0;
}
#endif

/**
 * Close the --alt-be device, upcie-hip, without destroying its GPU-issued queue, while the --be
 * device, upcie, keeps the controller open; the --be device must then create as many I/O queues
 * as before --alt-be was opened
 */
static int
sub_hip_queue_close(struct xnvme_cli *cli)
{
#ifdef XNVME_HIP_ENABLED
	struct xnvme_dev *alt_dev, *dev = cli->args.dev;
	struct xnvme_hip_queue *queue = NULL;
	uint32_t before = 0, after = 0;
	int err;

	err = count_queues(dev, &before);
	if (err) {
		return err;
	}

	err = open_alt(cli, &alt_dev);
	if (err) {
		return err;
	}
	err = xnvme_hip_queue_create(alt_dev, 32, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_hip_queue_create()", err);
		xnvme_dev_close(alt_dev);
		return err;
	}
	xnvme_dev_close(alt_dev);

	err = count_queues(dev, &after);
	if (err) {
		return err;
	}
	if (after != before) {
		fprintf(stderr, "FAIL: %u I/O queues after closing --alt-be, %u before\n", after,
			before);
		return -EIO;
	}
	printf("PASS: closing --alt-be deleted its queue (%u I/O queues before and after)\n",
	       after);

	return 0;
#else
	(void)cli;
	xnvme_cli_pinf("SKIPPED: xNVMe is built without HIP");

	return 0;
#endif
}

#ifdef XNVME_HIP_ENABLED
/* The leading fields of struct xnvme_hip_queue, which libxnvme_hip.h defines for hipcc only */
struct hip_queue_head {
	void *sq;
	void *cq;
	void *sqdb;
	void *cqdb;
	uint32_t qid;
};

/**
 * Open 'uri' with upcie and then with upcie-hip, so upcie opens the controller, create a
 * GPU-issued queue and close both devices; the doorbell that the GPU writes for the queue must
 * then no longer be registered with HIP
 */
static int
doorbells_released(struct xnvme_cli *cli, const char *uri)
{
	struct xnvme_opts opts = {0};
	struct xnvme_hip_queue *queue = NULL;
	struct xnvme_dev *dev, *hip_dev;
	struct hip_queue_head head;
	hipPointerAttribute_t attr;
	hipError_t herr;
	int err;

	xnvme_opts_set_defaults(&opts);
	opts.nsid = cli->args.dev_nsid;
	opts.homi_id = cli->args.homi_id;

	snprintf(opts.be, sizeof(opts.be), "%s", "upcie");
	err = xnvme_dev_open_uri(uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri(upcie)", err);
		return err;
	}
	snprintf(opts.be, sizeof(opts.be), "%s", "upcie-hip");
	err = xnvme_dev_open_uri(uri, &opts, &hip_dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri(upcie-hip)", err);
		xnvme_dev_close(dev);
		return err;
	}
	err = xnvme_hip_queue_create(hip_dev, 32, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_hip_queue_create()", err);
	} else {
		if (hipMemcpy(&head, queue, sizeof(head), hipMemcpyDeviceToHost) != hipSuccess) {
			err = -EIO;
			xnvme_cli_perr("hipMemcpy(queue)", err);
		}
		xnvme_hip_queue_destroy(hip_dev, queue);
	}
	xnvme_dev_close(hip_dev);
	xnvme_dev_close(dev);
	if (err) {
		return err;
	}

	herr = hipPointerGetAttributes(&attr, head.sqdb);
	(void)hipGetLastError();
	if ((herr == hipSuccess) && (attr.type != hipMemoryTypeUnregistered)) {
		fprintf(stderr,
			"FAIL: %s: the doorbells of qid(%u) are registered after closing\n", uri,
			head.qid);
		return -EIO;
	}

	return 0;
}

/**
 * Delete the queue pair 'qid' at the controller through 'dev', behind the back of the device
 * that created it
 */
static int
delete_qpair(struct xnvme_dev *dev, uint32_t qid)
{
	const struct {
		uint8_t opc;
		uint32_t qid_mask;
	} cmds[] = {
		{XNVME_SPEC_ADMIN_DELETE_IO_SUBMISSION_QUEUE_OPCODE,
		 XNVME_SPEC_ADMIN_DELETE_IO_SUBMISSION_QUEUE_CDW10_QID},
		{XNVME_SPEC_ADMIN_DELETE_IO_COMPLETION_QUEUE_OPCODE,
		 XNVME_SPEC_ADMIN_DELETE_IO_COMPLETION_QUEUE_CDW10_QID},
	};

	for (size_t i = 0; i < sizeof(cmds) / sizeof(*cmds); ++i) {
		struct xnvme_cmd_ctx ctx = {0};
		int err;

		xnvme_dev_get_cmd_ctx(dev, &ctx);
		ctx.cmd.common.cdw0 = xnvme_bits_set(
			ctx.cmd.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
			cmds[i].opc);
		ctx.cmd.common.cdw10 = xnvme_bits_set(ctx.cmd.common.cdw10, cmds[i].qid_mask, qid);

		err = xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			xnvme_cli_perr("xnvme_cmd_pass_admin(delete)", err ? err : -EIO);
			xnvme_cmd_ctx_pr(&ctx, XNVME_PR_DEF);
			return err ? err : -EIO;
		}
	}

	return 0;
}
#endif

/**
 * Create a GPU-issued queue on the --alt-be device, upcie-hip, delete it at the controller
 * through the --be device, upcie, and destroy it, so the deletion of xnvme_hip_queue_destroy()
 * fails; the CQ of the queue must then still be allocated after --alt-be is closed
 */
static int
sub_hip_queue_lost(struct xnvme_cli *cli)
{
#ifdef XNVME_HIP_ENABLED
	struct xnvme_dev *alt_dev, *dev = cli->args.dev;
	struct xnvme_hip_queue *queue = NULL;
	struct hip_queue_head head;
	hipPointerAttribute_t attr;
	hipError_t herr;
	int err;

	err = open_alt(cli, &alt_dev);
	if (err) {
		return err;
	}
	err = xnvme_hip_queue_create(alt_dev, 32, 0, &queue);
	if (err) {
		xnvme_cli_perr("xnvme_hip_queue_create()", err);
		xnvme_dev_close(alt_dev);
		return err;
	}
	if (hipMemcpy(&head, queue, sizeof(head), hipMemcpyDeviceToHost) != hipSuccess) {
		err = -EIO;
		xnvme_cli_perr("hipMemcpy(queue)", err);
	}
	if (!err) {
		err = delete_qpair(dev, head.qid);
	}
	xnvme_hip_queue_destroy(alt_dev, queue);
	xnvme_dev_close(alt_dev);
	if (err) {
		return err;
	}

	herr = hipPointerGetAttributes(&attr, head.cq);
	(void)hipGetLastError();
	if ((herr != hipSuccess) || (attr.type != hipMemoryTypeDevice)) {
		fprintf(stderr, "FAIL: the CQ of qid(%u) is freed; hipError_t(%d)\n", head.qid,
			herr);
		return -EIO;
	}
	printf("PASS: the CQ of qid(%u), whose deletion failed, is still allocated\n", head.qid);

	return 0;
#else
	(void)cli;
	xnvme_cli_pinf("SKIPPED: xNVMe is built without HIP");

	return 0;
#endif
}

/**
 * Keep an upcie-hip device of the first controller open, then open each controller of
 * --alt-uri with upcie and upcie-hip and close it again; closing a controller must release
 * the doorbells that the GPU-issued queues of the controller wrote
 */
static int
sub_hip_doorbells(struct xnvme_cli *cli)
{
#ifdef XNVME_HIP_ENABLED
	struct xnvme_dev *alt_dev;
	char *list = NULL;
	int ncycled = 0, err;

	if (!cli->args.alt_uri) {
		xnvme_cli_perr("Give the other controllers with --alt-uri", -EINVAL);
		return -EINVAL;
	}
	list = strdup(cli->args.alt_uri);
	if (!list) {
		return -errno;
	}

	/* Keeps the upcie-hip runtime, and with it the controller slots, across the closes */
	err = open_alt(cli, &alt_dev);
	if (err) {
		free(list);
		return err;
	}
	for (char *uri = strtok(list, ","); uri && !err; uri = strtok(NULL, ",")) {
		err = doorbells_released(cli, uri);
		ncycled += 1;
	}
	xnvme_dev_close(alt_dev);
	free(list);
	if (err) {
		return err;
	}
	printf("PASS: closing %d controllers released their doorbells\n", ncycled);

	return 0;
#else
	(void)cli;
	xnvme_cli_pinf("SKIPPED: xNVMe is built without HIP");

	return 0;
#endif
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"io-cmp",
		"Write via --be, read back via --alt-be, compare",
		"Write a known pattern to LBA 0 through the --be backend, read it back\n"
		"through the --alt-be backend, and verify the data matches.\n"
		"Both backends share the same NVMe controller on the same device URI.\n"
		"NOTE: overwrites LBA 0; only use on a device where that is safe.",
		sub_io_cmp,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LREQ},
		},
	},
	{
		"idfy-cmp",
		"Send Identify Controller via --be and --alt-be, compare responses",
		"Issue an Identify Controller command through each of the two backends\n"
		"sharing the same NVMe controller, then byte-compare the responses.\n"
		"A mismatch indicates dual-backend operation returned inconsistent data.",
		sub_idfy_cmp,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LREQ},
		},
	},
	{
		"hip-queue-close",
		"Close --alt-be with a GPU-issued queue and check the queue is deleted",
		"Create a GPU-issued queue on the --alt-be device, upcie-hip, and close that\n"
		"device without destroying the queue, while the --be device, upcie, keeps\n"
		"the controller open. The --be device must then create as many I/O queues\n"
		"as before --alt-be was opened.",
		sub_hip_queue_close,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LREQ},
		},
	},
	{
		"hip-queue-lost",
		"Fail the deletion of a GPU-issued queue and check its memory is kept",
		"Create a GPU-issued queue on the --alt-be device, upcie-hip, delete the\n"
		"queue at the controller through the --be device, upcie, and destroy the\n"
		"queue, so its deletion fails. After closing --alt-be, the CQ of the queue\n"
		"must still be allocated GPU memory, since the controller may still write\n"
		"to the CQ of a queue it did not delete.",
		sub_hip_queue_lost,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LREQ},
		},
	},
	{
		"hip-doorbells",
		"Close controllers that upcie opened and check their doorbells are released",
		"Keep the --alt-be device, upcie-hip, of the first controller open. Then open\n"
		"each controller of --alt-uri with upcie and with upcie-hip, create a\n"
		"GPU-issued queue and close both devices. The doorbells of the queue must\n"
		"then no longer be registered with HIP.",
		sub_hip_doorbells,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_BE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ALT_URI, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "dual-be - Dual-backend operation tests",
	.descr_short = "Test that two backends can share the same NVMe controller",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
