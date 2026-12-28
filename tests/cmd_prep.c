// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <libxnvme.h>

#if !defined(XNVME_CMD_PREP_ADM) || !defined(XNVME_CMD_PREP_IO) ||      \
	!defined(XNVME_CMD_PREP_NVM) || !defined(XNVME_CMD_PREP_ZNS) || \
	!defined(XNVME_CMD_PREP_KV) || !defined(XNVME_CMD_PREP_CP) ||   \
	!defined(XNVME_CMD_PREP_SLM)
#error "a header of the command preps does not define its XNVME_CMD_PREP_<SET>"
#endif

XNVME_STATIC_ASSERT(sizeof(struct xnvme_cmd_prep_adm_identify_args) ==
			    offsetof(struct xnvme_cmd_prep_adm_identify_args, rsvd11) + 5,
		    "The record has padding")
XNVME_STATIC_ASSERT(sizeof(struct xnvme_cmd_prep_adm_identify_args) % 8 == 0,
		    "The record is not a multiple of 8 bytes")

#define CHECK(cond)                                                             \
	do {                                                                    \
		if (!(cond)) {                                                  \
			xnvme_cli_pinf("FAILED: line %d: %s", __LINE__, #cond); \
			err = -EINVAL;                                          \
		}                                                               \
	} while (0)

static int
sub_fields(struct xnvme_cli *XNVME_UNUSED(cli))
{
	union xnvme_cmd_sqe sqe;
	int err = 0;

	struct xnvme_cmd_prep_nvm_read_args rd = {
		.nsid = 1,
		.slba = 0x1122334455667788ULL,
		.nlb = 7,
		.fua = 1,
		.dsm = 0x81,
	};
	CHECK(!xnvme_cmd_prep_nvm_read(&sqe, &rd));
	CHECK(sqe.cdw[0] == 0x02 && sqe.cdw[1] == 1);
	CHECK(sqe.cdw[10] == 0x55667788 && sqe.cdw[11] == 0x11223344);
	CHECK(sqe.cdw[12] == (7u | 1u << 30));
	CHECK(sqe.cdw[13] == 0x81);
	for (int i = 2; i < 10; ++i) {
		CHECK(sqe.cdw[i] == 0);
	}

	// NUMD and LPO are each split in two fields; an offset above 28 bits
	struct xnvme_cmd_prep_adm_get_log_page_args lp = {
		.nsid = 0xFFFFFFFF,
		.lid = 0x02,
		.numd = 0x12345,
		.lpo = 0x00000001F0000000ULL,
		.csi = 2,
		.lsi = 0xBEEF,
	};
	CHECK(!xnvme_cmd_prep_adm_get_log_page(&sqe, &lp));
	CHECK(sqe.cdw[0] == 0x02 && sqe.cdw[1] == 0xFFFFFFFF);
	CHECK(sqe.cdw[10] == (0x02u | 0x2345u << 16));
	CHECK(sqe.cdw[11] == (0x1u | 0xBEEFu << 16));
	CHECK(sqe.cdw[12] == 0xF0000000 && sqe.cdw[13] == 0x1);
	CHECK(sqe.cdw[14] == 2u << 24);

	// The key is in CDW2-3 and CDW14-15, its first byte in the lowest bits
	struct xnvme_cmd_prep_kv_store_args st = {
		.nsid = 1,
		.kv_key = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
		.kl = 16,
		.vs = 4096,
	};
	CHECK(!xnvme_cmd_prep_kv_store(&sqe, &st));
	CHECK(sqe.cdw[0] == 0x01 && sqe.cdw[10] == 4096 && (sqe.cdw[11] & 0xFF) == 16);
	CHECK(sqe.cdw[2] == 0x04030201 && sqe.cdw[3] == 0x08070605);
	CHECK(sqe.cdw[14] == 0x0C0B0A09 && sqe.cdw[15] == 0x100F0E0D);

	struct xnvme_cmd_prep_adm_set_features_args sf = {
		.fid = XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES,
		.sv = 1,
		.cdw11 = 0x00030003,
	};
	CHECK(!xnvme_cmd_prep_adm_set_features(&sqe, &sf));
	CHECK(sqe.cdw[0] == 0x09 && sqe.cdw[10] == (0x07u | 1u << 31));
	CHECK(sqe.cdw[11] == 0x00030003);

	struct xnvme_cmd_prep_adm_migration_send_args ms = {
		.sel = 0x2,
		.uidx = 3,
		.cdw11 = 0x01020007,
		.cdw12 = 0x1000,
		.cdw13 = 0x1,
		.cdw15 = 0x3FF,
	};
	CHECK(!xnvme_cmd_prep_adm_migration_send(&sqe, &ms));
	CHECK(sqe.cdw[0] == 0x41 && sqe.cdw[10] == 0x2 && sqe.cdw[14] == 3);
	CHECK(sqe.cdw[11] == 0x01020007 && sqe.cdw[12] == 0x1000);
	CHECK(sqe.cdw[13] == 0x1 && sqe.cdw[15] == 0x3FF);

	struct xnvme_cmd_prep_adm_controller_data_queue_args cdq = {
		.sel = 0x0,
		.mos = 0x1,
		.cdw11 = 0x00020001,
		.cdw12 = 0x400,
	};
	CHECK(!xnvme_cmd_prep_adm_controller_data_queue(&sqe, &cdq));
	CHECK(sqe.cdw[0] == 0x45 && sqe.cdw[10] == 0x00010000);
	CHECK(sqe.cdw[11] == 0x00020001 && sqe.cdw[12] == 0x400 && sqe.cdw[13] == 0);

	struct xnvme_cmd_prep_adm_keep_alive_args ka = {0};
	CHECK(!xnvme_cmd_prep_adm_keep_alive(&sqe, &ka) && sqe.cdw[0] == 0x18);

	// Computational Programs 1.3, Figures 16 to 21
	struct xnvme_cmd_prep_cp_execute_program_args ep = {
		.nsid = 1,
		.rsid = 0x1234,
		.pind = 5,
		.numr = 3,
		.dlen = 96,
		.cparam1 = 0x1122334455667788ULL,
		.cparam2 = 0x99AABBCCDDEEFF00ULL,
	};
	CHECK(!xnvme_cmd_prep_cp_execute_program(&sqe, &ep));
	CHECK(sqe.cdw[0] == 0x01 && sqe.cdw[1] == 1);
	CHECK(sqe.cdw[2] == 0x12340005 && sqe.cdw[3] == 3 && sqe.cdw[4] == 96);
	CHECK(sqe.cdw[10] == 0x55667788 && sqe.cdw[11] == 0x11223344);
	CHECK(sqe.cdw[12] == 0xDDEEFF00 && sqe.cdw[13] == 0x99AABBCC);

	// Computational Programs 1.3, Figures 40, 41, 43 and 44
	struct xnvme_cmd_prep_adm_load_program_args lpg = {
		.nsid = 1,
		.ptype = 0x80,
		.pind = 2,
		.psize = 8192,
		.numb = 4096,
		.loff = 4096,
	};
	CHECK(!xnvme_cmd_prep_adm_load_program(&sqe, &lpg));
	CHECK(sqe.cdw[0] == 0x85 && sqe.cdw[10] == (0x80u << 16 | 2u));
	CHECK(sqe.cdw[11] == 8192 && sqe.cdw[14] == 4096 && sqe.cdw[15] == 4096);
	lpg = (struct xnvme_cmd_prep_adm_load_program_args){.nsid = 1, .sel = 1, .pind = 0xFFFF};
	CHECK(!xnvme_cmd_prep_adm_load_program(&sqe, &lpg));
	CHECK(sqe.cdw[10] == (1u << 24 | 0xFFFFu));

	// Computational Programs 1.3, Figure 52
	struct xnvme_cmd_prep_adm_program_activation_management_args pam = {
		.nsid = 1,
		.sel = 1,
		.pind = 2,
	};
	CHECK(!xnvme_cmd_prep_adm_program_activation_management(&sqe, &pam));
	CHECK(sqe.cdw[0] == 0x88 && sqe.cdw[10] == (1u << 16 | 2u));

	// Computational Programs 1.3, Figures 47 and 48
	struct xnvme_cmd_prep_adm_memory_range_set_management_args mrs = {
		.nsid = 1,
		.rsid = 7,
		.sel = 1,
		.numr = 2,
	};
	CHECK(!xnvme_cmd_prep_adm_memory_range_set_management(&sqe, &mrs));
	CHECK(sqe.cdw[0] == 0x89 && sqe.cdw[10] == (7u << 16 | 1u) && sqe.cdw[11] == 2);

	// Subsystem Local Memory 1.3, Figures 9 to 11
	struct xnvme_cmd_prep_slm_memory_copy_args mc = {
		.nsid = 2,
		.len = 0x100002000ULL,
		.sdaddr = 0x200000040ULL,
		.desfmt = 4,
		.nr = 1,
	};
	CHECK(!xnvme_cmd_prep_slm_memory_copy(&sqe, &mc));
	CHECK(sqe.cdw[0] == 0x01 && sqe.cdw[1] == 2);
	CHECK(sqe.cdw[2] == 0x2000 && sqe.cdw[3] == 1);
	CHECK(sqe.cdw[10] == 0x40 && sqe.cdw[11] == 2 && sqe.cdw[12] == (4u << 8 | 1u));
	mc.desfmt = 0x10;
	CHECK(xnvme_cmd_prep_slm_memory_copy(&sqe, &mc) == -EINVAL);

	// Subsystem Local Memory 1.3, Figures 18 to 25
	struct xnvme_cmd_prep_slm_memory_read_args mr = {
		.nsid = 2, .sb = 0x100000004ULL, .rl = 512};
	CHECK(!xnvme_cmd_prep_slm_memory_read(&sqe, &mr));
	CHECK(sqe.cdw[0] == 0x02 && sqe.cdw[10] == 4 && sqe.cdw[11] == 1 && sqe.cdw[12] == 512);
	struct xnvme_cmd_prep_slm_memory_fill_args mf = {.nsid = 2, .sb = 8, .fl = 64};
	CHECK(!xnvme_cmd_prep_slm_memory_fill(&sqe, &mf));
	CHECK(sqe.cdw[0] == 0x04 && sqe.cdw[10] == 8 && sqe.cdw[11] == 0 && sqe.cdw[12] == 64);
	struct xnvme_cmd_prep_slm_memory_write_args mw = {.nsid = 2, .sb = 16, .wl = 4096};
	CHECK(!xnvme_cmd_prep_slm_memory_write(&sqe, &mw));
	CHECK(sqe.cdw[0] == 0x05 && sqe.cdw[10] == 16 && sqe.cdw[12] == 4096);

	return err;
}

static int
sub_conditions(struct xnvme_cli *XNVME_UNUSED(cli))
{
	struct xnvme_cmd_prep_nvm_read_args rd = {.nsid = 1};
	union xnvme_cmd_sqe sqe;
	int err = 0;

	// CDW13 is DSM when CETYPE is zero, and CEV otherwise
	rd.cev = 5;
	CHECK(xnvme_cmd_prep_nvm_read(&sqe, &rd) == -EINVAL);
	rd.cetype = 1;
	CHECK(!xnvme_cmd_prep_nvm_read(&sqe, &rd));
	CHECK(sqe.cdw[13] == 5 && ((sqe.cdw[12] >> 16) & 0xF) == 1);
	rd.dsm = 1;
	CHECK(xnvme_cmd_prep_nvm_read(&sqe, &rd) == -EINVAL);

	return err;
}

static int
sub_ranges(struct xnvme_cli *XNVME_UNUSED(cli))
{
	union xnvme_cmd_sqe sqe;
	int err = 0;

	struct xnvme_cmd_prep_nvm_read_args rd = {.prinfo = 0x10};
	CHECK(xnvme_cmd_prep_nvm_read(&sqe, &rd) == -EINVAL);

	struct xnvme_cmd_prep_adm_get_log_page_args lp = {.lsp = 0x80};
	CHECK(xnvme_cmd_prep_adm_get_log_page(&sqe, &lp) == -EINVAL);
	lp.lsp = 0x7F;
	CHECK(!xnvme_cmd_prep_adm_get_log_page(&sqe, &lp));

	return err;
}

static int
sub_sizes(struct xnvme_cli *XNVME_UNUSED(cli))
{
	struct xnvme_cmd_prep_adm_get_log_page_args lp = {
		.nsid = 0xFFFFFFFF,
		.lid = 0x02,
		.lpo = 0x1000,
	};
	struct {
		struct xnvme_cmd_prep_adm_get_log_page_args args;
		uint64_t more;
	} newer = {lp, 0};
	union xnvme_cmd_sqe sqe;
	int err = 0;

	CHECK(xnvme_cmd_prep_adm_get_log_page(NULL, &lp) == -EINVAL);
	CHECK(xnvme_cmd_prep_adm_get_log_page(&sqe, NULL) == -EINVAL);

	CHECK(xnvme_cmd_prep_adm_get_log_page_sized(&sqe, &lp, 0) == -EINVAL);
	CHECK(xnvme_cmd_prep_adm_get_log_page_sized(&sqe, &lp, sizeof(lp) - 4) == -EINVAL);

	// The record of an older caller: the fields it does not have are zero
	CHECK(!xnvme_cmd_prep_adm_get_log_page_sized(
		&sqe, &lp, offsetof(struct xnvme_cmd_prep_adm_get_log_page_args, lsi)));
	CHECK(sqe.cdw[1] == 0xFFFFFFFF && sqe.cdw[10] == 0x02 && sqe.cdw[12] == 0);

	// The record of a newer caller: -E2BIG unless the bytes beyond this record are zero
	CHECK(!xnvme_cmd_prep_adm_get_log_page_sized(&sqe, &newer.args, sizeof(newer)));
	CHECK(sqe.cdw[12] == 0x1000);
	newer.more = 1;
	CHECK(xnvme_cmd_prep_adm_get_log_page_sized(&sqe, &newer.args, sizeof(newer)) == -E2BIG);

	// A field that a newer caller has where this record is reserved: -EINVAL, not dropped
	struct xnvme_cmd_prep_adm_identify_args id = {
		.cns = XNVME_SPEC_BASE_CNS_IDENTIFY_CONTROLLER_DATA_STRUCTURE,
	};
	CHECK(!xnvme_cmd_prep_adm_identify(&sqe, &id));
	id.rsvd11[4] = 0x7;
	CHECK(xnvme_cmd_prep_adm_identify(&sqe, &id) == -EINVAL);

	struct xnvme_cmd_prep_nvm_write_args wr = {.nsid = 1};
	CHECK(!xnvme_cmd_prep_nvm_write(&sqe, &wr));
	wr.rsvd27[0] = 1;
	CHECK(xnvme_cmd_prep_nvm_write(&sqe, &wr) == -EINVAL);

	return err;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"fields",
		"Prepare commands and check each field's bits",
		"Prepare commands and check each field's bits",
		sub_fields,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"conditions",
		"Check the fields of a dword described by a condition",
		"Check the fields of a dword described by a condition",
		sub_conditions,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"ranges",
		"Check that a value wider than its field is refused",
		"Check that a value wider than its field is refused",
		sub_ranges,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"sizes",
		"Check records of no, a smaller and a larger size",
		"Check records of no, a smaller and a larger size",
		sub_sizes,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Exercise the command preps",
	.descr_short = "Exercise the command preps",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
