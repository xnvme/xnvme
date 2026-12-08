// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <string.h>
#include <libxnvme.h>
#include <xnvme_dev.h>

static struct xnvme_dev *
ctrlr_open(struct xnvme_cli *cli)
{
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev;
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return NULL;
	}

	opts.nsid = 0;

	err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		return NULL;
	}

	return dev;
}

static int
test_ctrlr_open(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev;
	const struct xnvme_ident *ident;

	dev = ctrlr_open(cli);
	if (!dev) {
		return -errno;
	}

	ident = xnvme_dev_get_ident(dev);
	if (ident->dtype != XNVME_DEV_TYPE_NVME_CONTROLLER) {
		xnvme_cli_pinf("FAILED: expected dtype CONTROLLER(%d), got %d",
			       XNVME_DEV_TYPE_NVME_CONTROLLER, ident->dtype);
		xnvme_dev_close(dev);
		return -EINVAL;
	}

	xnvme_cli_pinf("LGTM: controller-only dev_open");
	xnvme_dev_close(dev);
	return 0;
}

static int
test_ctrlr_idfy(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev;
	struct xnvme_spec_base_identify_controller *idfy = NULL;
	struct xnvme_cmd_ctx ctx;
	int err;

	dev = ctrlr_open(cli);
	if (!dev) {
		return -errno;
	}

	idfy = xnvme_buf_alloc(dev, sizeof(*idfy));
	if (!idfy) {
		xnvme_cli_perr("xnvme_buf_alloc()", -ENOMEM);
		xnvme_dev_close(dev);
		return -ENOMEM;
	}
	memset(idfy, 0, sizeof(*idfy));

	struct xnvme_cmd_prep_adm_identify_args args = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE,
	};

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, idfy, sizeof(*idfy), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("identify(CTRLR)", err ? err : -EIO);
		xnvme_buf_free(dev, idfy);
		xnvme_dev_close(dev);
		return err ? err : -EIO;
	}

	if (!idfy->mn[0]) {
		xnvme_cli_pinf("FAILED: model number is empty");
		xnvme_buf_free(dev, idfy);
		xnvme_dev_close(dev);
		return -EINVAL;
	}

	xnvme_cli_pinf("LGTM: Identify Controller via controller-only handle");
	xnvme_buf_free(dev, idfy);
	xnvme_dev_close(dev);
	return 0;
}

static int
test_ctrlr_nslist(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev;
	size_t idfy_nbytes = 4096; // The Active Namespace ID List, 1024 identifiers
	void *idfy = NULL;
	struct xnvme_cmd_ctx ctx;
	uint32_t *nslist;
	int err;

	dev = ctrlr_open(cli);
	if (!dev) {
		return -errno;
	}

	idfy = xnvme_buf_alloc(dev, idfy_nbytes);
	if (!idfy) {
		xnvme_cli_perr("xnvme_buf_alloc()", -ENOMEM);
		xnvme_dev_close(dev);
		return -ENOMEM;
	}
	memset(idfy, 0, idfy_nbytes);

	struct xnvme_cmd_prep_adm_identify_args args = {
		.cns = XNVME_SPEC_BASE_CNS_ACTIVE_NAMESPACE_ID_LIST,
	};

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, idfy, idfy_nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("identify(NSLIST)", err ? err : -EIO);
		xnvme_buf_free(dev, idfy);
		xnvme_dev_close(dev);
		return err ? err : -EIO;
	}

	nslist = idfy;
	if (!nslist[0]) {
		xnvme_cli_pinf("FAILED: namespace list is empty");
		xnvme_buf_free(dev, idfy);
		xnvme_dev_close(dev);
		return -ENOENT;
	}

	xnvme_cli_pinf("Active namespaces:");
	for (int i = 0; i < 1024 && nslist[i]; ++i) {
		xnvme_cli_pinf("  nsid: %u", nslist[i]);
	}

	xnvme_cli_pinf("LGTM: Identify Namespace List via controller-only handle");
	xnvme_buf_free(dev, idfy);
	xnvme_dev_close(dev);
	return 0;
}

static int
mdts_nbytes(struct xnvme_cli *cli, uint32_t spdk_fabrics, uint32_t *nbytes)
{
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev;
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}
	opts.spdk_fabrics = spdk_fabrics;

	err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		return err;
	}
	*nbytes = xnvme_dev_get_geo(dev)->mdts_nbytes;
	xnvme_dev_close(dev);

	return 0;
}

/**
 * The spdk backend assigns opts.spdk_fabrics, and the geometry caps MDTS at 16 KiB when it is
 * nonzero; a value the caller leaves in it must not cap the MDTS of any backend
 */
static int
test_ctrlr_mdts(struct xnvme_cli *cli)
{
	uint32_t clear = 0, stale = 0;
	int err;

	err = mdts_nbytes(cli, 0, &clear);
	if (!err) {
		err = mdts_nbytes(cli, 1, &stale);
	}
	if (err) {
		return err;
	}

	xnvme_cli_pinf("mdts_nbytes: %u with opts.spdk_fabrics 0, %u with 1", clear, stale);
	if (clear != stale) {
		xnvme_cli_pinf("FAILED: opts.spdk_fabrics from the caller changed mdts_nbytes");
		return -EINVAL;
	}

	return 0;
}

//
// Command-Line Interface (CLI) definition
//
static int
test_ctrlr_gfeat_nqueues(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = ctrlr_open(cli);
	struct xnvme_cmd_prep_adm_get_features_args args = {
		.sel = XNVME_SPEC_ADMIN_GET_FEATURES_CDW10_SEL_CURRENT,
		.fid = XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES,
	};
	uint32_t feat = 0;
	struct xnvme_cmd_ctx ctx;
	int err;

	if (!dev) {
		return -errno;
	}

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_cmd_prep_adm_get_features(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		xnvme_cli_perr("get_features(NQUEUES)", err);
		err = err ? err : -EIO;
		goto exit;
	}
	feat = ctx.cpl.dw0;

	// NSQA and NCQA are zero-based
	xnvme_cli_pinf("nsq: %u, ncq: %u",
		       (uint32_t)xnvme_bits_get(
			       feat, XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES_CQE_DW0_NSQA) +
			       1,
		       (uint32_t)xnvme_bits_get(
			       feat, XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES_CQE_DW0_NCQA) +
			       1);
	err = 0;

exit:
	xnvme_dev_close(dev);

	return err;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"mdts",
		"MDTS of the geometry, with a stale opts.spdk_fabrics",
		"Open the device twice, with opts.spdk_fabrics 0 and 1, and compare mdts_nbytes",
		test_ctrlr_mdts,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
	{
		"gfeat-nqueues",
		"Number of Queues, by Get Features",
		"Number of Queues, by Get Features",
		test_ctrlr_gfeat_nqueues,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"open",
		"Open controller with nsid=0, verify dtype",
		"Open controller with nsid=0, verify dtype",
		test_ctrlr_open,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"idfy",
		"Open controller, send Identify Controller",
		"Open controller, send Identify Controller",
		test_ctrlr_idfy,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
	{
		"nslist",
		"Open controller, send Identify Namespace List",
		"Open controller, send Identify Namespace List",
		test_ctrlr_nslist,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ADMIN_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Controller-only dev_open tests",
	.descr_short = "Test opening NVMe controllers with nsid=0",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
