// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <libxnvme.h>
#include <libxnvme_spec_cp_pp.h>

#define LOG_NBYTES 4096

static int
enumerate_cb(struct xnvme_dev *dev, void *cb_args)
{
	uint32_t *ns_count_ref = cb_args;
	const struct xnvme_ident *ident;

	ident = xnvme_dev_get_ident(dev);
	if (ident->csi != XNVME_SPEC_BASE_CSI_COMPUTATIONAL_PROGRAMS_COMMAND_SET) {
		return XNVME_ENUMERATE_DEV_CLOSE;
	}

	if (*ns_count_ref == 0) {
		fprintf(stdout, "\n");
	}

	fprintf(stdout, "  - {");
	xnvme_ident_yaml(stdout, ident, 0, ", ", 0);
	fprintf(stdout, "}\n");

	*ns_count_ref = *ns_count_ref + 1;

	return XNVME_ENUMERATE_DEV_CLOSE;
}

static int
cmd_enumerate(struct xnvme_cli *cli)
{
	struct xnvme_opts opts = {0};
	uint32_t ns_count = 0;
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}

	fprintf(stdout, "xnvme_enumeration:");

	err = xnvme_enumerate(cli->args.sys_uri, &opts, *enumerate_cb, &ns_count);
	if (err) {
		xnvme_cli_perr("xnvme_enumerate()", err);
		return err;
	}

	if (ns_count == 0) {
		fprintf(stdout, "~\n");
	}

	return 0;
}

static struct xnvme_cmd_ctx
ctx_of(struct xnvme_dev *dev)
{
	struct xnvme_cmd_ctx ctx = {0};

	xnvme_dev_get_cmd_ctx(dev, &ctx);

	return ctx;
}

/**
 * Store the size of the file at 'path' in 'nbytes'
 *
 * @return On success, 0. On error, negative errno.
 */
static int
file_nbytes(const char *path, size_t *nbytes)
{
	FILE *stream;
	long end;
	int err = 0;

	stream = fopen(path, "rb");
	if (!stream) {
		return -errno;
	}
	if (fseek(stream, 0, SEEK_END) || (end = ftell(stream)) < 0) {
		err = errno ? -errno : -EIO;
	} else {
		*nbytes = (size_t)end;
	}
	fclose(stream);

	return err;
}

static uint32_t
nsid_of(struct xnvme_cli *cli)
{
	return cli->given[XNVME_CLI_OPT_NSID] ? cli->args.nsid : xnvme_dev_get_nsid(cli->args.dev);
}

/**
 * Report a failed command, printing its completion, and return the error to exit with
 */
static int
cmd_failed(const char *what, struct xnvme_cmd_ctx *ctx, int err)
{
	xnvme_cli_perr(what, err);
	xnvme_cmd_ctx_pr(ctx, XNVME_PR_DEF);

	return err ? err : -EIO;
}

/**
 * Parse 'text', ranges as 'nsid:start:nbytes' separated by commas, into the Memory Range
 * Descriptors of Computational Programs 1.3, Figure 34
 *
 * @return On success, the number of ranges. On error, negative errno: -EINVAL for text that is
 * no such list, or a range that does not fit the fields; -E2BIG for more than 'max' ranges.
 */
static int
ranges_parse(const char *text, struct xnvme_spec_cp_memory_range_descriptor *mrd, int max)
{
	const char *pos = text;
	int nranges = 0;

	if (!text || !*text) {
		return -EINVAL;
	}

	while (*pos) {
		unsigned long long nsid, start, nbytes;
		char *end;

		if (nranges == max) {
			return -E2BIG;
		}

		errno = 0;
		nsid = strtoull(pos, &end, 0);
		if (errno || *end != ':') {
			return -EINVAL;
		}
		start = strtoull(end + 1, &end, 0);
		if (errno || *end != ':') {
			return -EINVAL;
		}
		nbytes = strtoull(end + 1, &end, 0);
		if (errno || (*end && *end != ',') || nsid > UINT32_MAX || nbytes > UINT32_MAX) {
			return -EINVAL;
		}

		memset(&mrd[nranges], 0, sizeof(mrd[nranges]));
		mrd[nranges].mnsid = (uint32_t)nsid;
		mrd[nranges].sb = start;
		mrd[nranges].len = (uint32_t)nbytes;
		nranges += 1;

		pos = *end ? end + 1 : end;
	}

	return nranges;
}

static int
cmd_idfy(struct xnvme_cli *cli, bool ctrlr)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	void *idfy;
	int err;

	idfy = xnvme_buf_alloc(dev, 4096);
	if (!idfy) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(idfy, 0, 4096);

	struct xnvme_cmd_prep_adm_identify_args args = {
		.nsid = ctrlr ? 0 : nsid_of(cli),
		.cns = ctrlr ? XNVME_SPEC_BASE_CNS_IO_COMMAND_SET_SPECIFIC_IDENTIFY_CONTROLLER_DATA_STRUCTURE
			     : XNVME_SPEC_BASE_CNS_IO_COMMAND_SET_SPECIFIC_IDENTIFY_NAMESPACE_DATA_STRUCTURE,
		.csi = XNVME_SPEC_BASE_CSI_COMPUTATIONAL_PROGRAMS_COMMAND_SET,
	};

	err = xnvme_cmd_prep_adm_identify(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, idfy, 4096, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("identify", &ctx, err);
		goto exit;
	}

	if (ctrlr) {
		xnvme_spec_cp_identify_controller_fpr(stdout, idfy, NULL);
	} else {
		xnvme_spec_cp_identify_namespace_fpr(stdout, idfy, NULL);
	}

	if (cli->args.data_output) {
		xnvme_cli_pinf("Dumping to: '%s'", cli->args.data_output);
		err = xnvme_buf_to_file(idfy, 4096, cli->args.data_output);
		if (err) {
			xnvme_cli_perr("xnvme_buf_to_file()", err);
		}
	}

exit:
	xnvme_buf_free(dev, idfy);

	return err;
}

static int
cmd_idfy_ns(struct xnvme_cli *cli)
{
	return cmd_idfy(cli, false);
}

static int
cmd_idfy_ctrlr(struct xnvme_cli *cli)
{
	return cmd_idfy(cli, true);
}

/**
 * Read the log page 'lid' of the Computational Programs Command Set into a buffer of
 * LOG_NBYTES, or of --data-nbytes when given, and print it
 */
static int
cmd_log(struct xnvme_cli *cli, uint8_t lid)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	size_t nbytes = cli->given[XNVME_CLI_OPT_DATA_NBYTES] ? cli->args.data_nbytes : LOG_NBYTES;
	void *log;
	int err;

	if (nbytes < 64 || nbytes % 4) {
		xnvme_cli_pinf("--data-nbytes must be a multiple of 4 and at least 64");
		return -EINVAL;
	}

	log = xnvme_buf_alloc(dev, nbytes);
	if (!log) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(log, 0, nbytes);

	struct xnvme_cmd_prep_adm_get_log_page_args args = {
		.nsid = nsid_of(cli),
		.lid = lid,
		.csi = XNVME_SPEC_BASE_CSI_COMPUTATIONAL_PROGRAMS_COMMAND_SET,
		.numd = nbytes / 4 - 1,
	};

	err = xnvme_cmd_prep_adm_get_log_page(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, log, nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("get-log-page", &ctx, err);
		goto exit;
	}

	switch (lid) {
	case XNVME_SPEC_CP_LOG_PAGE_PROGRAM_LIST:
		xnvme_spec_cp_log_program_list_fpr(stdout, log, nbytes, NULL);
		break;
	case XNVME_SPEC_CP_LOG_PAGE_DOWNLOADABLE_PROGRAM_TYPES_LIST:
		xnvme_spec_cp_log_downloadable_program_types_fpr(stdout, log, nbytes, NULL);
		break;
	case XNVME_SPEC_CP_LOG_PAGE_MEMORY_RANGE_SET_LIST:
		xnvme_spec_cp_log_memory_range_set_list_fpr(stdout, log, nbytes, NULL);
		break;
	}

	if (cli->args.data_output) {
		xnvme_cli_pinf("Dumping to: '%s'", cli->args.data_output);
		err = xnvme_buf_to_file(log, nbytes, cli->args.data_output);
		if (err) {
			xnvme_cli_perr("xnvme_buf_to_file()", err);
		}
	}

exit:
	xnvme_buf_free(dev, log);

	return err;
}

static int
cmd_log_programs(struct xnvme_cli *cli)
{
	return cmd_log(cli, XNVME_SPEC_CP_LOG_PAGE_PROGRAM_LIST);
}

static int
cmd_log_ptypes(struct xnvme_cli *cli)
{
	return cmd_log(cli, XNVME_SPEC_CP_LOG_PAGE_DOWNLOADABLE_PROGRAM_TYPES_LIST);
}

static int
cmd_log_rsets(struct xnvme_cli *cli)
{
	return cmd_log(cli, XNVME_SPEC_CP_LOG_PAGE_MEMORY_RANGE_SET_LIST);
}

/**
 * Read the program in --data-input and load it at --pind with Load Program commands
 *
 * Each command transfers the largest multiple of the Load Program Granularity that fits the
 * maximum data transfer size; the last piece is padded with zeros to the granularity, and PSIZE
 * is the size of the file.
 */
static int
cmd_load(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	const struct xnvme_spec_cp_identify_namespace *idfy =
		(const void *)xnvme_dev_get_ns_css(dev);
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	size_t lpg_nbytes, chunk_nbytes, psize, padded;
	void *buf = NULL;
	int err;

	if (!idfy || idfy->lpg > 30) {
		xnvme_cli_pinf("no usable Identify Namespace data of the CP set");
		return -EINVAL;
	}
	lpg_nbytes = idfy->lpg < 2 ? 4 : (size_t)1 << idfy->lpg;
	chunk_nbytes = (geo->mdts_nbytes / lpg_nbytes) * lpg_nbytes;
	if (!chunk_nbytes) {
		xnvme_cli_pinf("LPG of %zu bytes exceeds MDTS of %" PRIu32 " bytes", lpg_nbytes,
			       geo->mdts_nbytes);
		return -EINVAL;
	}

	err = file_nbytes(cli->args.data_input, &psize);
	if (err || !psize || psize > UINT32_MAX) {
		err = err ? err : -EINVAL;
		xnvme_cli_perr("the size of --data-input", err);
		return err;
	}
	padded = (psize + lpg_nbytes - 1) / lpg_nbytes * lpg_nbytes;

	buf = xnvme_buf_alloc(dev, padded);
	if (!buf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(buf, 0, padded);

	err = xnvme_buf_from_file(buf, psize, cli->args.data_input);
	if (err) {
		xnvme_cli_perr("xnvme_buf_from_file()", err);
		goto exit;
	}

	xnvme_cli_pinf("load: {pind: %" PRIu32 ", ptype: 0x%x, psize: %zu, chunk: %zu}",
		       cli->args.pind, cli->args.ptype, psize, chunk_nbytes);

	for (size_t loff = 0; loff < padded; loff += chunk_nbytes) {
		size_t numb = (padded - loff) < chunk_nbytes ? (padded - loff) : chunk_nbytes;

		struct xnvme_cmd_prep_adm_load_program_args args = {
			.nsid = nsid_of(cli),
			.ptype = (uint8_t)cli->args.ptype,
			.pind = (uint16_t)cli->args.pind,
			.psize = (uint32_t)psize,
			.numb = (uint32_t)numb,
			.loff = (uint32_t)loff,
		};

		err = xnvme_cmd_prep_adm_load_program(&ctx.cmd, &args);
		if (!err) {
			err = xnvme_cmd_pass_admin(&ctx, (uint8_t *)buf + loff, numb, NULL, 0);
		}
		if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
			err = cmd_failed("load-program", &ctx, err);
			goto exit;
		}
	}

exit:
	xnvme_buf_free(dev, buf);

	return err;
}

static int
cmd_unload(struct xnvme_cli *cli)
{
	struct xnvme_cmd_ctx ctx = ctx_of(cli->args.dev);
	int err;

	struct xnvme_cmd_prep_adm_load_program_args args = {
		.nsid = nsid_of(cli),
		.sel = XNVME_SPEC_ADMIN_LOAD_PROGRAM_CDW10_SEL_UNLOAD_THE_PROGRAM_SPECIFIED_BY_PIND,
		.pind = (uint16_t)cli->args.pind,
	};

	err = xnvme_cmd_prep_adm_load_program(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		return cmd_failed("load-program(unload)", &ctx, err);
	}

	return 0;
}

static int
cmd_activation(struct xnvme_cli *cli, uint8_t sel)
{
	struct xnvme_cmd_ctx ctx = ctx_of(cli->args.dev);
	int err;

	struct xnvme_cmd_prep_adm_program_activation_management_args args = {
		.nsid = nsid_of(cli),
		.sel = sel,
		.pind = (uint16_t)cli->args.pind,
	};

	err = xnvme_cmd_prep_adm_program_activation_management(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		return cmd_failed("program-activation-management", &ctx, err);
	}

	return 0;
}

static int
cmd_activate(struct xnvme_cli *cli)
{
	return cmd_activation(cli,
			      XNVME_SPEC_ADMIN_PROGRAM_ACTIVATION_MANAGEMENT_CDW10_SEL_ACTIVATE);
}

static int
cmd_deactivate(struct xnvme_cli *cli)
{
	return cmd_activation(cli,
			      XNVME_SPEC_ADMIN_PROGRAM_ACTIVATION_MANAGEMENT_CDW10_SEL_DEACTIVATE);
}

static int
cmd_rset_create(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	struct xnvme_spec_cp_memory_range_definitions *defs;
	int nranges, err;

	defs = xnvme_buf_alloc(dev, sizeof(*defs));
	if (!defs) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(defs, 0, sizeof(*defs));

	nranges = ranges_parse(cli->args.ranges, defs->mrd, 128);
	if (nranges < 0) {
		err = nranges;
		xnvme_cli_perr("--ranges", err);
		goto exit;
	}

	struct xnvme_cmd_prep_adm_memory_range_set_management_args args = {
		.nsid = nsid_of(cli),
		.sel = XNVME_SPEC_ADMIN_MEMORY_RANGE_SET_MANAGEMENT_CDW10_SEL_CREATE,
		.numr = (uint8_t)nranges,
	};

	err = xnvme_cmd_prep_adm_memory_range_set_management(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, defs, sizeof(*defs), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("memory-range-set-management(create)", &ctx, err);
		goto exit;
	}

	fprintf(stdout, "rset: {rsid: %" PRIu32 ", nmr: %d}\n",
		ctx.cpl.dw0 & XNVME_SPEC_ADMIN_MEMORY_RANGE_SET_MANAGEMENT_CREATE_CQE_DW0_RSID,
		nranges);

exit:
	xnvme_buf_free(dev, defs);

	return err;
}

static int
cmd_rset_delete(struct xnvme_cli *cli)
{
	struct xnvme_cmd_ctx ctx = ctx_of(cli->args.dev);
	int err;

	struct xnvme_cmd_prep_adm_memory_range_set_management_args args = {
		.nsid = nsid_of(cli),
		.rsid = (uint16_t)cli->args.rsid,
		.sel = XNVME_SPEC_ADMIN_MEMORY_RANGE_SET_MANAGEMENT_CDW10_SEL_DELETE,
	};

	err = xnvme_cmd_prep_adm_memory_range_set_management(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, NULL, 0, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		return cmd_failed("memory-range-set-management(delete)", &ctx, err);
	}

	return 0;
}

/**
 * Execute the program at --pind; with --rsid zero and --ranges given, the data buffer starts
 * with the Memory Range Descriptors, followed by the content of --data-input, if any
 */
static int
cmd_exec(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	struct xnvme_spec_cp_memory_range_descriptor mrd[128];
	size_t pdata_nbytes = 0, dbuf_nbytes;
	uint8_t *dbuf = NULL;
	int nranges = 0, err;

	if (cli->args.ranges) {
		if (cli->args.rsid) {
			xnvme_cli_pinf("--ranges and a non-zero --rsid exclude each other");
			return -EINVAL;
		}
		nranges = ranges_parse(cli->args.ranges, mrd, 128);
		if (nranges < 0) {
			xnvme_cli_perr("--ranges", nranges);
			return nranges;
		}
	}
	if (cli->args.data_input) {
		err = file_nbytes(cli->args.data_input, &pdata_nbytes);
		if (err) {
			xnvme_cli_perr("the size of --data-input", err);
			return err;
		}
	}

	dbuf_nbytes = nranges * sizeof(*mrd) + pdata_nbytes;
	if (dbuf_nbytes > UINT32_MAX) {
		return -EINVAL;
	}
	if (dbuf_nbytes) {
		dbuf = xnvme_buf_alloc(dev, dbuf_nbytes);
		if (!dbuf) {
			err = -errno;
			xnvme_cli_perr("xnvme_buf_alloc()", err);
			return err;
		}
		memcpy(dbuf, mrd, nranges * sizeof(*mrd));
		if (pdata_nbytes) {
			err = xnvme_buf_from_file(dbuf + nranges * sizeof(*mrd), pdata_nbytes,
						  cli->args.data_input);
			if (err) {
				xnvme_cli_perr("xnvme_buf_from_file()", err);
				goto exit;
			}
		}
	}

	struct xnvme_cmd_prep_cp_execute_program_args args = {
		.nsid = nsid_of(cli),
		.rsid = (uint16_t)cli->args.rsid,
		.pind = (uint16_t)cli->args.pind,
		.numr = (uint32_t)nranges,
		.dlen = (uint32_t)dbuf_nbytes,
		.cparam1 = cli->args.cparam1,
		.cparam2 = cli->args.cparam2,
	};

	err = xnvme_cmd_prep_cp_execute_program(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, dbuf, dbuf_nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("execute-program", &ctx, err);
		goto exit;
	}

	// The Return Value of the program, Computational Programs 1.3, Figure 23
	fprintf(stdout,
		"exec: {pind: %" PRIu32 ", cdw0: 0x%08" PRIx32 ", cdw1: 0x%08" PRIx32 "}\n",
		cli->args.pind, ctx.cpl.dw0, ctx.cpl.dw1);

exit:
	xnvme_buf_free(dev, dbuf);

	return err;
}

//
// Command-Line Interface (CLI) definition
//

#define DEV_OPTS                                                                                \
	{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP}, {XNVME_CLI_OPT_URI, XNVME_CLI_POSA},    \
		{XNVME_CLI_OPT_NSID, XNVME_CLI_LOPT}, {XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LOPT}, \
		{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT}, {XNVME_CLI_OPT_ADMIN, XNVME_CLI_LOPT},      \
	{                                                                                       \
		XNVME_CLI_OPT_SYNC, XNVME_CLI_LOPT                                              \
	}

static struct xnvme_cli_sub g_subs[] = {
	{"enum",
	 "Enumerate Computational Programs namespaces on the system",
	 "Enumerate Computational Programs namespaces on the system",
	 cmd_enumerate,
	 {
		 {XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
		 {XNVME_CLI_OPT_SYS_URI, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_FLAGS, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_ADMIN, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_SYNC, XNVME_CLI_LOPT},
	 }},
	{"idfy-ns",
	 "Computational Programs specific Identify Namespace",
	 "Computational Programs specific Identify Namespace, CNS 05h CSI 04h",
	 cmd_idfy_ns,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"idfy-ctrlr",
	 "Computational Programs specific Identify Controller",
	 "Computational Programs specific Identify Controller, CNS 06h CSI 04h",
	 cmd_idfy_ctrlr,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"log-programs",
	 "Retrieve the Program List log page",
	 "Retrieve the Program List log page, LID 82h",
	 cmd_log_programs,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"log-ptypes",
	 "Retrieve the Downloadable Program Types List log page",
	 "Retrieve the Downloadable Program Types List log page, LID 83h",
	 cmd_log_ptypes,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"log-rsets",
	 "Retrieve the Memory Range Set List log page",
	 "Retrieve the Memory Range Set List log page, LID 84h",
	 cmd_log_rsets,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"load",
	 "Load the program in a file with Load Program",
	 "Load the program in --data-input at --pind with Load Program commands",
	 cmd_load,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_PIND, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_PTYPE, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_INPUT, XNVME_CLI_LREQ},
	 }},
	{"unload",
	 "Unload a program with Load Program",
	 "Unload the program at --pind with Load Program, SEL 1b; --pind 65535 unloads all",
	 cmd_unload,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_PIND, XNVME_CLI_LREQ},
	 }},
	{"activate",
	 "Activate a program with Program Activation Management",
	 "Activate the program at --pind with Program Activation Management, SEL 1h",
	 cmd_activate,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_PIND, XNVME_CLI_LREQ},
	 }},
	{"deactivate",
	 "Deactivate a program with Program Activation Management",
	 "Deactivate the program at --pind with Program Activation Management, SEL 0h; --pind "
	 "65535 deactivates all",
	 cmd_deactivate,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_PIND, XNVME_CLI_LREQ},
	 }},
	{"rset-create",
	 "Create a Memory Range Set with Memory Range Set Management",
	 "Create a Memory Range Set of --ranges, 'nsid:start:nbytes' separated by commas, with "
	 "Memory Range Set Management, SEL 0h; prints the RSID of the completion",
	 cmd_rset_create,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_RANGES, XNVME_CLI_LREQ},
	 }},
	{"rset-delete",
	 "Delete a Memory Range Set with Memory Range Set Management",
	 "Delete the Memory Range Set --rsid with Memory Range Set Management, SEL 1h",
	 cmd_rset_delete,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_RSID, XNVME_CLI_LREQ},
	 }},
	{"exec",
	 "Execute a program with Execute Program",
	 "Execute the program at --pind on the Memory Range Set --rsid, or on --ranges, with "
	 "--cparam1, --cparam2 and the program data in --data-input; prints the completion",
	 cmd_exec,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_PIND, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_RSID, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_RANGES, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_CPARAM1, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_CPARAM2, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DATA_INPUT, XNVME_CLI_LOPT},
	 }},
};

static struct xnvme_cli g_cli = {
	.title = "Computational Programs Utility",
	.descr_short = "Load, activate and execute programs on a Computational Programs namespace",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
