// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <libxnvme.h>
#include <libxnvme_spec_slm_pp.h>

#define LOG_NBYTES 4096

static int
enumerate_cb(struct xnvme_dev *dev, void *cb_args)
{
	uint32_t *ns_count_ref = cb_args;
	const struct xnvme_ident *ident;

	ident = xnvme_dev_get_ident(dev);
	if (ident->csi != XNVME_SPEC_BASE_CSI_SUBSYSTEM_LOCAL_MEMORY_COMMAND_SET) {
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

/**
 * Check that a Starting Byte and a length are dword granular, as Figures 9 to 25 require
 */
static int
dword_granular(uint64_t sb, uint64_t nbytes)
{
	if ((sb | nbytes) & 0x3) {
		xnvme_cli_pinf("the offset and the length must be multiples of 4 bytes");
		return -EINVAL;
	}

	return 0;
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
		.csi = XNVME_SPEC_BASE_CSI_SUBSYSTEM_LOCAL_MEMORY_COMMAND_SET,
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
		xnvme_spec_slm_identify_controller_fpr(stdout, idfy, NULL);
	} else {
		xnvme_spec_slm_identify_namespace_fpr(stdout, idfy, NULL);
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

static int
cmd_log_addressable(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	size_t nbytes = cli->given[XNVME_CLI_OPT_DATA_NBYTES] ? cli->args.data_nbytes : LOG_NBYTES;
	void *log;
	int err;

	if (nbytes < 16 || nbytes % 4) {
		xnvme_cli_pinf("--data-nbytes must be a multiple of 4 and at least 16");
		return -EINVAL;
	}

	log = xnvme_buf_alloc(dev, nbytes);
	if (!log) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(log, 0, nbytes);

	// The log page is of controller scope, Subsystem Local Memory 1.3, 4.1.5.1
	struct xnvme_cmd_prep_adm_get_log_page_args args = {
		.nsid = 0,
		.lid = XNVME_SPEC_SLM_LOG_PAGE_HOST_ADDRESSABLE_NAMESPACES,
		.csi = XNVME_SPEC_BASE_CSI_SUBSYSTEM_LOCAL_MEMORY_COMMAND_SET,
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

	xnvme_spec_slm_log_host_addressable_namespaces_fpr(stdout, log, nbytes, NULL);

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
cmd_read(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	size_t nbytes = cli->args.data_nbytes;
	void *dbuf;
	int err;

	err = dword_granular(cli->args.offset, nbytes);
	if (err || !nbytes || nbytes > UINT32_MAX) {
		return err ? err : -EINVAL;
	}

	dbuf = xnvme_buf_alloc(dev, nbytes);
	if (!dbuf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(dbuf, 0, nbytes);

	struct xnvme_cmd_prep_slm_memory_read_args args = {
		.nsid = nsid_of(cli),
		.sb = cli->args.offset,
		.rl = (uint32_t)nbytes,
	};

	err = xnvme_cmd_prep_slm_memory_read(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, dbuf, nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("memory-read", &ctx, err);
		goto exit;
	}

	fprintf(stdout, "read: {sb: 0x%" PRIx64 ", rl: %zu}\n", cli->args.offset, nbytes);

	if (cli->args.data_output) {
		xnvme_cli_pinf("Dumping to: '%s'", cli->args.data_output);
		err = xnvme_buf_to_file(dbuf, nbytes, cli->args.data_output);
		if (err) {
			xnvme_cli_perr("xnvme_buf_to_file()", err);
		}
	}

exit:
	xnvme_buf_free(dev, dbuf);

	return err;
}

static int
cmd_write(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	size_t nbytes;
	void *dbuf;
	int err;

	err = file_nbytes(cli->args.data_input, &nbytes);
	if (err) {
		xnvme_cli_perr("the size of --data-input", err);
		return err;
	}
	if (cli->given[XNVME_CLI_OPT_DATA_NBYTES]) {
		if (cli->args.data_nbytes > nbytes) {
			xnvme_cli_pinf("--data-nbytes exceeds the size of --data-input");
			return -EINVAL;
		}
		nbytes = cli->args.data_nbytes;
	}
	err = dword_granular(cli->args.offset, nbytes);
	if (err || !nbytes || nbytes > UINT32_MAX) {
		return err ? err : -EINVAL;
	}

	dbuf = xnvme_buf_alloc(dev, nbytes);
	if (!dbuf) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}

	err = xnvme_buf_from_file(dbuf, nbytes, cli->args.data_input);
	if (err) {
		xnvme_cli_perr("xnvme_buf_from_file()", err);
		goto exit;
	}

	struct xnvme_cmd_prep_slm_memory_write_args args = {
		.nsid = nsid_of(cli),
		.sb = cli->args.offset,
		.wl = (uint32_t)nbytes,
	};

	err = xnvme_cmd_prep_slm_memory_write(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, dbuf, nbytes, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("memory-write", &ctx, err);
		goto exit;
	}

	fprintf(stdout, "write: {sb: 0x%" PRIx64 ", wl: %zu}\n", cli->args.offset, nbytes);

exit:
	xnvme_buf_free(dev, dbuf);

	return err;
}

static int
cmd_fill(struct xnvme_cli *cli)
{
	struct xnvme_cmd_ctx ctx = ctx_of(cli->args.dev);
	size_t nbytes = cli->args.data_nbytes;
	int err;

	err = dword_granular(cli->args.offset, nbytes);
	if (err || !nbytes || nbytes > UINT32_MAX) {
		return err ? err : -EINVAL;
	}

	struct xnvme_cmd_prep_slm_memory_fill_args args = {
		.nsid = nsid_of(cli),
		.sb = cli->args.offset,
		.fl = (uint32_t)nbytes,
	};

	err = xnvme_cmd_prep_slm_memory_fill(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, NULL, 0, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		return cmd_failed("memory-fill", &ctx, err);
	}

	fprintf(stdout, "fill: {sb: 0x%" PRIx64 ", fl: %zu}\n", cli->args.offset, nbytes);

	return 0;
}

/**
 * Parse 'text', ranges as 'nsid:start:nbytes' separated by commas, into the Source Range
 * entries of Copy Descriptor Format 4h, Subsystem Local Memory 1.3, Figure 13
 *
 * @return On success, the number of ranges. On error, negative errno: -EINVAL for text that is
 * no such list, or a range that does not fit the fields; -E2BIG for more than 'max' ranges.
 */
static int
ranges_parse(const char *text, struct xnvme_spec_slm_source_range *range, int max, uint64_t *len)
{
	const char *pos = text;
	int nranges = 0;

	*len = 0;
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

		memset(&range[nranges], 0, sizeof(range[nranges]));
		range[nranges].snsid = (uint32_t)nsid;
		range[nranges].saddr = start;
		range[nranges].nbyte = (uint32_t)nbytes;
		*len += nbytes;
		nranges += 1;

		pos = *end ? end + 1 : end;
	}

	return nranges;
}

/**
 * Set CDF4E in the Host Behavior Support feature, read with Get Features first so that the
 * other fields keep their values
 *
 * A controller processes Memory Copy in a descriptor format that the host has not enabled as if
 * the format is not supported, Subsystem Local Memory 1.3, 3.2.1. A controller reset clears the
 * feature, so it is set in the process that sends the copy.
 */
static int
enable_copy_format_4h(struct xnvme_dev *dev)
{
	struct xnvme_spec_base_host_behavior_support *hbs;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	int err;

	hbs = xnvme_buf_alloc(dev, sizeof(*hbs));
	if (!hbs) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(hbs, 0, sizeof(*hbs));

	struct xnvme_cmd_prep_adm_get_features_args get = {
		.fid = XNVME_SPEC_BASE_FEATURE_HOST_BEHAVIOR_SUPPORT,
	};

	err = xnvme_cmd_prep_adm_get_features(&ctx.cmd, &get);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, hbs, sizeof(*hbs), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("get-features(host-behavior-support)", &ctx, err);
		goto exit;
	}
	if (hbs->cdfe & XNVME_SPEC_BASE_HOST_BEHAVIOR_SUPPORT_CDFE_CDF4E) {
		goto exit;
	}
	hbs->cdfe |= XNVME_SPEC_BASE_HOST_BEHAVIOR_SUPPORT_CDFE_CDF4E;

	struct xnvme_cmd_prep_adm_set_features_args set = {
		.fid = XNVME_SPEC_BASE_FEATURE_HOST_BEHAVIOR_SUPPORT,
	};

	ctx = ctx_of(dev);
	err = xnvme_cmd_prep_adm_set_features(&ctx.cmd, &set);
	if (!err) {
		err = xnvme_cmd_pass_admin(&ctx, hbs, sizeof(*hbs), NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("set-features(host-behavior-support)", &ctx, err);
		goto exit;
	}
	xnvme_cli_pinf("enabled Copy Descriptor Format 4h in Host Behavior Support");

exit:
	xnvme_buf_free(dev, hbs);

	return err;
}

static int
cmd_copy(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_cmd_ctx ctx = ctx_of(dev);
	struct xnvme_spec_slm_source_range_entries_for_copy_descriptor_format_4h *entries;
	uint64_t len;
	int nranges, err;

	entries = xnvme_buf_alloc(dev, sizeof(*entries));
	if (!entries) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		return err;
	}
	memset(entries, 0, sizeof(*entries));

	nranges = ranges_parse(cli->args.ranges, entries->source_range, 128, &len);
	if (nranges < 0) {
		err = nranges;
		xnvme_cli_perr("--ranges", err);
		goto exit;
	}
	err = dword_granular(cli->args.offset, len);
	if (err) {
		goto exit;
	}
	err = enable_copy_format_4h(dev);
	if (err) {
		goto exit;
	}

	struct xnvme_cmd_prep_slm_memory_copy_args args = {
		.nsid = nsid_of(cli),
		.len = len,
		.sdaddr = cli->args.offset,
		.desfmt = XNVME_SPEC_SLM_DESFMT_SOURCE_RANGE_ENTRIES_COPY_DESCRIPTOR_FORMAT_4H,
		.nr = (uint8_t)(nranges - 1),
	};

	err = xnvme_cmd_prep_slm_memory_copy(&ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass(&ctx, entries, nranges * sizeof(entries->source_range[0]),
				     NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		err = cmd_failed("memory-copy", &ctx, err);
		goto exit;
	}

	fprintf(stdout, "copy: {sdaddr: 0x%" PRIx64 ", len: %" PRIu64 ", nr: %d}\n",
		cli->args.offset, len, nranges);

exit:
	xnvme_buf_free(dev, entries);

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
	 "Enumerate Subsystem Local Memory namespaces on the system",
	 "Enumerate Subsystem Local Memory namespaces on the system",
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
	 "Subsystem Local Memory specific Identify Namespace",
	 "Subsystem Local Memory specific Identify Namespace, CNS 05h CSI 03h",
	 cmd_idfy_ns,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"idfy-ctrlr",
	 "Subsystem Local Memory specific Identify Controller",
	 "Subsystem Local Memory specific Identify Controller, CNS 06h CSI 03h",
	 cmd_idfy_ctrlr,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"log-addressable",
	 "Retrieve the Host Addressable Namespaces log page",
	 "Retrieve the Host Addressable Namespaces log page, LID 85h",
	 cmd_log_addressable,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LOPT},
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"read",
	 "Read bytes with Memory Read",
	 "Read --data-nbytes from byte --offset with Memory Read, optionally to --data-output",
	 cmd_read,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_OFFSET, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_OUTPUT, XNVME_CLI_LOPT},
	 }},
	{"write",
	 "Write the bytes of a file with Memory Write",
	 "Write --data-input, or its first --data-nbytes, at byte --offset with Memory Write",
	 cmd_write,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_OFFSET, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_INPUT, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LOPT},
	 }},
	{"fill",
	 "Fill bytes with Memory Fill",
	 "Fill --data-nbytes from byte --offset with Memory Fill",
	 cmd_fill,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_OFFSET, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_DATA_NBYTES, XNVME_CLI_LREQ},
	 }},
	{"copy",
	 "Copy byte ranges with Memory Copy",
	 "Copy --ranges, 'nsid:start:nbytes' separated by commas, to byte --offset with Memory "
	 "Copy in Copy Descriptor Format 4h, after enabling that format in the Host Behavior "
	 "Support feature",
	 cmd_copy,
	 {
		 DEV_OPTS,
		 {XNVME_CLI_OPT_OFFSET, XNVME_CLI_LREQ},
		 {XNVME_CLI_OPT_RANGES, XNVME_CLI_LREQ},
	 }},
};

static struct xnvme_cli g_cli = {
	.title = "Subsystem Local Memory Utility",
	.descr_short = "Read, write, fill and copy bytes of a Subsystem Local Memory namespace",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
