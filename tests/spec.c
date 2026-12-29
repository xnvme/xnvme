// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <string.h>
#include <libxnvme.h>
#include <libxnvme_spec_base_pp.h>
#include <libxnvme_spec_boot_pp.h>
#include <libxnvme_spec_cp_pp.h>
#include <libxnvme_spec_kv_pp.h>
#include <libxnvme_spec_mi_pp.h>
#include <libxnvme_spec_nvm_pp.h>
#include <libxnvme_spec_pcie_pp.h>
#include <libxnvme_spec_rdma_pp.h>
#include <libxnvme_spec_slm_pp.h>
#include <libxnvme_spec_tcp_pp.h>
#include <libxnvme_spec_zns_pp.h>

/**
 * The masks of each field of bits fit the field, which the structure must still
 * have: a field renamed or narrowed without its masks fails the build
 */
#define FITS(type, field, mask)                                                       \
	((uint64_t)(mask) / ((uint64_t)1 << (4 * XNVME_SIZEOF_MEMBER(type, field))) / \
		 ((uint64_t)1 << (4 * XNVME_SIZEOF_MEMBER(type, field))) ==           \
	 0)

XNVME_STATIC_ASSERT(FITS(struct xnvme_spec_fs_idfy_ctrlr, caps,
			 XNVME_SPEC_FS_IDFY_CTRLR_CAPS_DIRECT),
		    "caps of struct xnvme_spec_fs_idfy_ctrlr")
XNVME_STATIC_ASSERT(FITS(struct xnvme_spec_fs_idfy_ctrlr, properties,
			 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_PERMISSIONS_POSIX |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_PERMISSIONS_ACL |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_STAMP_CREATION |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_STAMP_ACCESS |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_STAMP_CHANGE |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_STAMP_ARCHIVE |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_HARDLINKS |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_SYMLINKS |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_CASE_SENSITIVE |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_CASE_PRESERVING |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_JOURNALING_BLOCK |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_JOURNALING_META |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_SNAPSHOTTING |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_COMPRESSED |
				 XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_ENCRYPTED),
		    "properties of struct xnvme_spec_fs_idfy_ctrlr")
XNVME_STATIC_ASSERT(offsetof(struct xnvme_spec_fs_idfy_ctrlr, caps) == 520,
		    "caps of struct xnvme_spec_fs_idfy_ctrlr")
XNVME_STATIC_ASSERT(offsetof(struct xnvme_spec_fs_idfy_ctrlr, limits) == 528,
		    "limits of struct xnvme_spec_fs_idfy_ctrlr")
XNVME_STATIC_ASSERT(offsetof(struct xnvme_spec_fs_idfy_ctrlr, properties) == 560,
		    "properties of struct xnvme_spec_fs_idfy_ctrlr")
XNVME_STATIC_ASSERT(offsetof(struct xnvme_spec_fs_idfy_ctrlr, iosizes) == 568,
		    "iosizes of struct xnvme_spec_fs_idfy_ctrlr")

/**
 * The offsets of the Fabrics records that the rdma backend sends and receives, as Base 2.4 has
 * them: the generated headers assert no layout themselves
 */
#define AT(type, field, off) \
	XNVME_STATIC_ASSERT(offsetof(type, field) == (off), #field " of " #type)
#define SIZE(type, nbytes) XNVME_STATIC_ASSERT(sizeof(type) == (nbytes), "size of " #type)

SIZE(struct xnvme_spec_base_keyed_sgl_data_block_descriptor, 16)
AT(struct xnvme_spec_base_keyed_sgl_data_block_descriptor, len, 8)
AT(struct xnvme_spec_base_keyed_sgl_data_block_descriptor, key, 11)
AT(struct xnvme_spec_base_keyed_sgl_data_block_descriptor, sglid, 15)
SIZE(struct xnvme_spec_base_connect_command_submission_queue_entry, 64)
AT(struct xnvme_spec_base_connect_command_submission_queue_entry, fctype, 4)
AT(struct xnvme_spec_base_connect_command_submission_queue_entry, sgl1, 24)
AT(struct xnvme_spec_base_connect_command_submission_queue_entry, qid, 42)
AT(struct xnvme_spec_base_connect_command_submission_queue_entry, sqsize, 44)
AT(struct xnvme_spec_base_connect_command_submission_queue_entry, cattr, 46)
SIZE(struct xnvme_spec_base_connect_command_data, 1024)
AT(struct xnvme_spec_base_connect_command_data, cntlid, 16)
AT(struct xnvme_spec_base_connect_command_data, subnqn, 256)
AT(struct xnvme_spec_base_connect_command_data, hostnqn, 512)
SIZE(struct xnvme_spec_base_connect_response, 16)
SIZE(struct xnvme_spec_base_property_get_command_submission_queue_entry, 64)
AT(struct xnvme_spec_base_property_get_command_submission_queue_entry, attrib, 40)
AT(struct xnvme_spec_base_property_get_command_submission_queue_entry, ofst, 44)
SIZE(struct xnvme_spec_base_property_get_response, 16)
SIZE(struct xnvme_spec_base_property_set_command_submission_queue_entry, 64)
AT(struct xnvme_spec_base_property_set_command_submission_queue_entry, attrib, 40)
AT(struct xnvme_spec_base_property_set_command_submission_queue_entry, ofst, 44)
AT(struct xnvme_spec_base_property_set_command_submission_queue_entry, value, 48)
SIZE(struct xnvme_spec_base_log_discovery, 1024)
AT(struct xnvme_spec_base_log_discovery, tdlpl, 20)
SIZE(struct xnvme_spec_base_discovery_log_page_entry, 1024)
AT(struct xnvme_spec_base_discovery_log_page_entry, trsvcid, 32)
AT(struct xnvme_spec_base_discovery_log_page_entry, subnqn, 256)
AT(struct xnvme_spec_base_discovery_log_page_entry, traddr, 512)
AT(struct xnvme_spec_base_registers, cc, 0x14)
AT(struct xnvme_spec_base_registers, csts, 0x1c)

struct offset_case {
	const char *name;
	size_t offset; ///< As the structure has it
	size_t spec;   ///< As the specification has it
};

#define OFFSET(type, field, spec) {#type "." #field, offsetof(type, field), spec}

static const struct offset_case g_offsets[] = {
	OFFSET(struct xnvme_spec_nvm_identify_namespace, nsfeat, 24),
	OFFSET(struct xnvme_spec_nvm_identify_namespace, flbas, 26),
	OFFSET(struct xnvme_spec_nvm_identify_namespace, dps, 29),
	OFFSET(struct xnvme_spec_nvm_identify_namespace, dlfeat, 33),
	OFFSET(struct xnvme_spec_nvm_identify_namespace, lbaf, 128),
	OFFSET(struct xnvme_spec_base_identify_controller, cmic, 76),
	OFFSET(struct xnvme_spec_base_identify_controller, ver, 80),
	OFFSET(struct xnvme_spec_base_identify_controller, oaes, 92),
	OFFSET(struct xnvme_spec_base_identify_controller, ctratt, 96),
	OFFSET(struct xnvme_spec_base_identify_controller, oacs, 256),
	OFFSET(struct xnvme_spec_base_identify_controller, lpa, 261),
	OFFSET(struct xnvme_spec_base_identify_controller, sanicap, 328),
	OFFSET(struct xnvme_spec_base_identify_controller, sqes, 512),
	OFFSET(struct xnvme_spec_base_identify_controller, oncs, 520),
	OFFSET(struct xnvme_spec_base_identify_controller, vwc, 525),
	OFFSET(struct xnvme_spec_base_identify_controller, sgls, 536),
	OFFSET(struct xnvme_spec_base_identify_controller, ioccsz, 1792),
	OFFSET(struct xnvme_spec_base_identify_controller, psd, 2048),
	OFFSET(struct xnvme_spec_base_power_state_descriptor, mxps_nops, 3),
	OFFSET(struct xnvme_spec_base_power_state_descriptor, apw_aps, 22),
};

static int
sub_idfy_offsets(struct xnvme_cli *XNVME_UNUSED(cli))
{
	int err = 0;

	for (size_t i = 0; i < sizeof(g_offsets) / sizeof(*g_offsets); ++i) {
		if (g_offsets[i].offset != g_offsets[i].spec) {
			xnvme_cli_pinf("FAILED: %s: offset %zu != %zu", g_offsets[i].name,
				       g_offsets[i].offset, g_offsets[i].spec);
			err = -EINVAL;
		}
	}

	return err;
}

static int
sub_idfy_masks(struct xnvme_cli *XNVME_UNUSED(cli))
{
	uint8_t raw[4096] = {0};
	struct xnvme_spec_nvm_identify_namespace ns;
	struct xnvme_spec_base_identify_controller ctrlr;
	int err = 0;

	raw[26] = 0x5a; // Identify Namespace FLBAS: format 0xa, extended, format MSB 0x2
	memcpy(&ns, raw, sizeof(ns));
	if (xnvme_bits_get(ns.flbas, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_FLBAS_FIDXL) != 0xa ||
	    !xnvme_bits_get(ns.flbas, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_FLBAS_MTELBA) ||
	    xnvme_bits_get(ns.flbas, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_FLBAS_FIDXU) != 0x2) {
		xnvme_cli_pinf("FAILED: flbas: %#" PRIx8, ns.flbas);
		err = -EINVAL;
	}

	memset(raw, 0, sizeof(raw));
	raw[521] = 0x01; // Identify Controller ONCS bit 8: copy
	raw[331] = 0xc0; // Identify Controller SANICAP bits 31:30: NODMMAS
	memcpy(&ctrlr, raw, sizeof(ctrlr));
	if (!xnvme_bits_get(ctrlr.oncs, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMCPYS) ||
	    xnvme_bits_get(ctrlr.oncs, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMCMPS)) {
		xnvme_cli_pinf("FAILED: oncs: %#" PRIx16, ctrlr.oncs);
		err = -EINVAL;
	}
	if (xnvme_bits_get(ctrlr.sanicap, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_SANICAP_NODMMAS) !=
	    0x3) {
		xnvme_cli_pinf("FAILED: sanicap: %#" PRIx32, ctrlr.sanicap);
		err = -EINVAL;
	}

	return err;
}

static int
sub_status_masks(struct xnvme_cli *XNVME_UNUSED(cli))
{
	uint8_t raw[sizeof(struct xnvme_spec_base_completion_queue_entry)] = {0};
	struct xnvme_spec_base_completion_queue_entry cpl;
	int err = 0;

	raw[14] = 0x05; // Completion Queue Entry DW3 bits 31:16: phase tag, status code 0x2,
	raw[15] = 0x82; // status code type 0x1, do not retry
	memcpy(&cpl, raw, sizeof(cpl));

	if (!xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_P) ||
	    xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC) != 0x2 ||
	    xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT) != 0x1 ||
	    xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_CRD) ||
	    xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_M) ||
	    !xnvme_bits_get(cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_DNR)) {
		xnvme_cli_pinf("FAILED: status: %#" PRIx16, cpl.status);
		err = -EINVAL;
	}

	return err;
}

static int
sub_sqe_dwords(struct xnvme_cli *XNVME_UNUSED(cli))
{
	union xnvme_cmd_sqe sqe = {0};
	int err = 0;

	sqe.cdw[0] = 0x4102;     // Dword 0: opcode 0x02, FUSE 0x1, PSDT 0x1
	sqe.cdw[1] = 0x12345678; // Dword 1: namespace identifier
	sqe.cdw[6] = 0x1;        // Dwords 6 and 7: PRP entry 1
	sqe.cdw[10] = 0xa;       // Dword 10

	if (xnvme_bits_get(sqe.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC) !=
		    0x02 ||
	    xnvme_bits_get(sqe.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_FUSE) !=
		    0x1 ||
	    xnvme_bits_get(sqe.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_PSDT) !=
		    0x1 ||
	    sqe.common.nsid != 0x12345678 || sqe.common.dptr.prp1_prp2.prp1 != 0x1 ||
	    sqe.common.cdw10 != 0xa) {
		xnvme_cli_pinf("FAILED: cdw0: %#" PRIx32 ", nsid: %#" PRIx32 ", cdw10: %#" PRIx32,
			       sqe.common.cdw0, sqe.common.nsid, sqe.common.cdw10);
		err = -EINVAL;
	}

	return err;
}

static int
sub_fs_masks(struct xnvme_cli *XNVME_UNUSED(cli))
{
	uint8_t raw[sizeof(struct xnvme_spec_fs_idfy_ctrlr)] = {0};
	struct xnvme_spec_fs_idfy_ctrlr ctrlr;
	int err = 0;

	raw[520] = 0x01; // File-system Identify Controller caps: direct
	raw[561] = 0x40; // properties bit 14: encrypted
	memcpy(&ctrlr, raw, sizeof(ctrlr));
	if (!xnvme_bits_get(ctrlr.caps, XNVME_SPEC_FS_IDFY_CTRLR_CAPS_DIRECT) ||
	    xnvme_bits_get(ctrlr.properties,
			   XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_PERMISSIONS_POSIX) ||
	    !xnvme_bits_get(ctrlr.properties, XNVME_SPEC_FS_IDFY_CTRLR_PROPERTIES_ENCRYPTED)) {
		xnvme_cli_pinf("FAILED: caps: %#" PRIx64 ", properties: %#" PRIx64, ctrlr.caps,
			       ctrlr.properties);
		err = -EINVAL;
	}

	return err;
}

static int
sub_pif_reftag(struct xnvme_cli *XNVME_UNUSED(cli))
{
	static uint8_t data[4096];
	uint8_t md[16];
	const uint8_t g64[6] = {0x00, 0x00, 0x89, 0xab, 0xcd, 0xef};
	const uint8_t g16[4] = {0x89, 0xab, 0xcd, 0xef};
	struct xnvme_pi_ctx ctx = {0};
	int err = 0;

	// 64b Guard: the reference tag is the low bits of the 48 bits of bytes 15:10
	memset(md, 0, sizeof(md));
	if (xnvme_pi_ctx_init(&ctx, sizeof(data), sizeof(md), false, false, XNVME_PI_TYPE1,
			      XNVME_PI_FLAGS_REFTAG_CHECK, 0x89abcdef, 0, 0,
			      XNVME_SPEC_NVM_PIF_64B_GUARD_PROTECTION_INFORMATION)) {
		xnvme_cli_pinf("FAILED: xnvme_pi_ctx_init(64b)");
		return -EINVAL;
	}
	xnvme_pi_generate(&ctx, data, md, 1);
	if (memcmp(&md[10], g64, sizeof(g64)) || xnvme_pi_verify(&ctx, data, md, 1)) {
		xnvme_cli_pinf("FAILED: 64b guard: reference tag in bytes 15:10");
		err = -EINVAL;
	}

	// 16b Guard: the reference tag is bytes 7:4
	memset(md, 0, sizeof(md));
	if (xnvme_pi_ctx_init(&ctx, sizeof(data), 8, false, false, XNVME_PI_TYPE1,
			      XNVME_PI_FLAGS_REFTAG_CHECK, 0x89abcdef, 0, 0,
			      XNVME_SPEC_NVM_PIF_16B_GUARD_PROTECTION_INFORMATION)) {
		xnvme_cli_pinf("FAILED: xnvme_pi_ctx_init(16b)");
		return -EINVAL;
	}
	xnvme_pi_generate(&ctx, data, md, 1);
	if (memcmp(&md[4], g16, sizeof(g16)) || xnvme_pi_verify(&ctx, data, md, 1)) {
		xnvme_cli_pinf("FAILED: 16b guard: reference tag in bytes 7:4");
		err = -EINVAL;
	}

	return err;
}

static void
put_le(uint8_t *buf, size_t offset, uint64_t value, size_t nbytes)
{
	for (size_t i = 0; i < nbytes; ++i) {
		buf[offset + i] = (uint8_t)(value >> (8 * i));
	}
}

/**
 * Print with 'pr' into a temporary file, and check that what it printed contains each string of
 * 'has' and none of 'lacks', both lists ending with NULL
 */
static int
printed_has(int (*pr)(FILE *, const void *, size_t), const void *data, size_t nbytes,
	    const char *const *has, const char *const *lacks, const char *what)
{
	static char text[1 << 16];
	size_t nread;
	FILE *stream;
	int err = 0;

	stream = tmpfile();
	if (!stream) {
		xnvme_cli_pinf("FAILED: tmpfile(), errno: %d", errno);
		return -errno;
	}
	pr(stream, data, nbytes);
	rewind(stream);
	nread = fread(text, 1, sizeof(text) - 1, stream);
	fclose(stream);
	text[nread] = '\0';

	for (; *has; ++has) {
		if (!strstr(text, *has)) {
			xnvme_cli_pinf("FAILED: %s lacks '%s' in:\n%s", what, *has, text);
			err = -EINVAL;
		}
	}
	for (; lacks && *lacks; ++lacks) {
		if (strstr(text, *lacks)) {
			xnvme_cli_pinf("FAILED: %s has '%s' in:\n%s", what, *lacks, text);
			err = -EINVAL;
		}
	}

	return err;
}

static int
pr_cp_idfy_ns(FILE *stream, const void *data, size_t XNVME_UNUSED(nbytes))
{
	return xnvme_spec_cp_identify_namespace_fpr(stream, data, NULL);
}

static int
pr_cp_programs(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_cp_log_program_list_fpr(stream, data, nbytes, NULL);
}

static int
pr_cp_ptypes(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_cp_log_downloadable_program_types_fpr(stream, data, nbytes, NULL);
}

static int
pr_cp_rsets(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_cp_log_memory_range_set_list_fpr(stream, data, nbytes, NULL);
}

static int
pr_slm_idfy_ns(FILE *stream, const void *data, size_t XNVME_UNUSED(nbytes))
{
	return xnvme_spec_slm_identify_namespace_fpr(stream, data, NULL);
}

static int
pr_slm_addressable(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_slm_log_host_addressable_namespaces_fpr(stream, data, nbytes, NULL);
}

// The members that the spec headers mark @reserved, which the printers leave out
static const char *const g_no_rsvd[] = {"rsvd", NULL};

/**
 * Print identify data and log pages of the Computational Programs and Subsystem Local Memory
 * command sets, written byte by byte at the offsets of their figures, with the printers that yace
 * emits into libxnvme_spec_cp_pp.h and libxnvme_spec_slm_pp.h, which print the entries of a log
 * page that its count gives and its bytes hold
 */
static int
sub_cp_slm_pp(struct xnvme_cli *XNVME_UNUSED(cli))
{
	uint8_t buf[4096];
	int err = 0;

	// Computational Programs 1.3, Figure 36
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 4, 2);
	put_le(buf, 2, 8, 2);
	put_le(buf, 4, 12, 2);
	put_le(buf, 6, 16, 1);
	put_le(buf, 8, 64, 8);
	put_le(buf, 16, 12, 1);
	err |= printed_has(pr_cp_idfy_ns, buf, sizeof(buf),
			   (const char *[]){"xnvme_spec_cp_identify_namespace:\n", "  maxact: 4\n",
					    "  maxmemrs: 8\n", "  mrsg: 12\n", "  maxmemr: 16\n",
					    "  maxpb: 64\n", "  lpg: 12\n", NULL},
			   g_no_rsvd, "the CP Identify Namespace");

	// Computational Programs 1.3, Figures 26 and 27: PEOCC 01b, ACT 1b and PIT 001b
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 2, 4);
	put_le(buf, 64, 0x1 | 0x1 << 2 | 0x1 << 3, 1);
	put_le(buf, 65, 0xC0, 1);
	put_le(buf, 72, 0x1122334455667788ULL, 8);
	err |= printed_has(
		pr_cp_programs, buf, 192,
		(const char *[]){
			"  numd: 2\n",
			"  program: [{\"byte_00\": {\"val\": 13, \"peocc\": 1, \"act\": 1,"
			" \"pit\": 1}, \"ptype\": 192, \"pid\": 1234605616436508552}, {",
			NULL},
		g_no_rsvd, "the Program List");
	err |= printed_has(pr_cp_programs, buf, 128,
			   (const char *[]){"\"pid\": 1234605616436508552}]\n", NULL},
			   (const char *[]){"}, {", "rsvd", NULL},
			   "the Program List read in part");

	// Computational Programs 1.3, Figures 28 and 30
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 1, 4);
	put_le(buf, 32, 0xC1, 1);
	put_le(buf, 33, 1, 1);
	put_le(buf, 40, 0xAB, 1);
	err |= printed_has(
		pr_cp_ptypes, buf, 64,
		(const char *[]){"  numd: 1\n",
				 "  downloadable_program_type_descriptor: [{\"ptype\": 193,"
				 " \"ver\": 1, \"spt\": [171, 0,",
				 NULL},
		g_no_rsvd, "the Downloadable Program Types List");

	// Computational Programs 1.3, Figures 32 to 34: the first set at byte 4
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 1, 4);
	put_le(buf, 4, 3, 2);
	put_le(buf, 6, 2, 4);
	put_le(buf, 36, 2, 4);
	put_le(buf, 40, 4096, 4);
	put_le(buf, 44, 0x1000, 8);
	put_le(buf, 68, 2, 4);
	put_le(buf, 72, 512, 4);
	put_le(buf, 76, 0x3000, 8);
	err |= printed_has(
		pr_cp_rsets, buf, 100,
		(const char *[]){"  numd: 1\n",
				 "  memory_range_set: [{\"rsid\": 3, \"nmr\": 2,"
				 " \"memory_range_descriptor\": [{\"mnsid\": 2, \"len\": 4096,"
				 " \"sb\": 4096}, {\"mnsid\": 2, \"len\": 512,"
				 " \"sb\": 12288}]}]\n",
				 NULL},
		g_no_rsvd, "the Memory Range Set List");
	err |= printed_has(pr_cp_rsets, buf, 68, (const char *[]){"\"len\": 4096,", NULL},
			   (const char *[]){"\"len\": 512,", "rsvd", NULL},
			   "the Memory Range Set List read in part");

	// Subsystem Local Memory 1.3, Figures 29 and 30: VAL is bit 127 of F0
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 1 << 20, 8);
	put_le(buf, 9, 4, 4);
	put_le(buf, 13, 65536, 8);
	put_le(buf, 21, 4096, 4);
	put_le(buf, 25, 7, 1);
	put_le(buf, 527, 0x80, 1);
	err |= printed_has(pr_slm_idfy_ns, buf, sizeof(buf),
			   (const char *[]){"xnvme_spec_slm_identify_namespace:\n",
					    "  nsze: 1048576\n", "  nf: 0\n", "  nowg: 4\n",
					    "  mcmcl: 65536\n", "  mcmssrl: 4096\n",
					    "  mcmsrc: 7\n", "  f: [{\"ds\": 0,",
					    "\"val\": 128}, {\"ds\": 0,", NULL},
			   g_no_rsvd, "the SLM Identify Namespace");

	// Subsystem Local Memory 1.3, Figures 26 and 27
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 1, 2);
	put_le(buf, 16, 5, 4);
	put_le(buf, 20, 0x1, 1);
	put_le(buf, 24, 0x100000, 8);
	err |= printed_has(
		pr_slm_addressable, buf, 32,
		(const char *[]){"  n: 1\n",
				 "  addressable_namespace: [{\"nsid\": 5, \"mat\": {\"val\": 1,"
				 " \"bara\": 1, \"cxla\": 0}, \"memo\": 1048576}]\n",
				 NULL},
		g_no_rsvd, "the Host Addressable Namespaces");

	return err ? -EINVAL : 0;
}

static int
pr_idfy_ctrlr(FILE *stream, const void *data, size_t XNVME_UNUSED(nbytes))
{
	return xnvme_spec_base_identify_controller_fpr(stream, data, NULL);
}

static int
pr_ruhu(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_base_log_reclaim_unit_handle_usage_fpr(stream, data, nbytes, NULL);
}

static int
pr_fdp_config(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_base_log_fdp_configurations_fpr(stream, data, nbytes, NULL);
}

static int
pr_nid(FILE *stream, const void *data, size_t nbytes)
{
	return xnvme_spec_base_namespace_identification_descriptor_fpr(stream, data, nbytes, NULL);
}

static int
pr_zone(FILE *stream, const void *data, size_t XNVME_UNUSED(nbytes))
{
	return xnvme_spec_zns_zone_descriptor_fpr(stream, data, NULL);
}

/**
 * Print structures of the Base and Zoned Namespace specifications, written byte by byte at the
 * offsets of their figures, with the printers that yace emits into the printer header of each
 * spec header, which print a field of text as a string; all the printer headers are included
 */
static int
sub_spec_pp(struct xnvme_cli *XNVME_UNUSED(cli))
{
	uint8_t buf[4096];
	int err = 0;

	// Base 2.4, Figure 339: VID, SN, MN, FR, and ONCS with DSM and Write Zeroes
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 0x144d, 2);
	memcpy(&buf[4], "S123                ", 20);
	memcpy(&buf[24], "Model", 5);
	memcpy(&buf[64], "FW1", 3);
	put_le(buf, 520, 0x4 | 0x8, 2);
	err |= printed_has(pr_idfy_ctrlr, buf, sizeof(buf),
			   (const char *[]){"xnvme_spec_base_identify_controller:\n",
					    "  vid: 5197\n", "  sn: \"S123                \"\n",
					    "  mn: \"Model\"\n", "  fr: \"FW1\"\n",
					    "  oncs: {val: 0xc,", " nvmdsmsv: 0x1, nvmwzsv: 0x1,",
					    NULL},
			   g_no_rsvd, "the Identify Controller");

	// Base 2.4, Figures 298 and 299: two Reclaim Unit Handle Usage Descriptors
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 2, 2);
	put_le(buf, 8, 1, 1);
	put_le(buf, 16, 2, 1);
	err |= printed_has(
		pr_ruhu, buf, 24,
		(const char *[]){"  nruh: 2\n",
				 "  reclaim_unit_handle_usage_descriptor: [{\"ruha\": 1},"
				 " {\"ruha\": 2}]\n",
				 NULL},
		g_no_rsvd, "the Reclaim Unit Handle Usage");
	err |= printed_has(
		pr_ruhu, buf, 16,
		(const char *[]){"  reclaim_unit_handle_usage_descriptor: [{\"ruha\": 1}]\n",
				 NULL},
		(const char *[]){"\"ruha\": 2", "rsvd", NULL},
		"the Reclaim Unit Handle Usage read in part");

	// Base 2.4, Figures 293 to 295: two FDP Configuration Descriptors, as long as their DSZE,
	// the first with 8 Vendor Specific bytes after its Reclaim Unit Handle Descriptor
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 1, 2);
	put_le(buf, 4, 16 + 76 + 68, 4);
	put_le(buf, 16, 76, 2);
	put_le(buf, 16 + 3, 8, 1);
	put_le(buf, 16 + 4, 3, 4);
	put_le(buf, 16 + 8, 1, 2);
	put_le(buf, 16 + 64, 0x1, 1);
	memset(&buf[16 + 68], 0xff, 8);
	put_le(buf, 92, 68, 2);
	put_le(buf, 92 + 4, 5, 4);
	put_le(buf, 92 + 8, 1, 2);
	put_le(buf, 92 + 64, 0x2, 1);
	err |= printed_has(pr_fdp_config, buf, 16 + 76 + 68,
			   (const char *[]){"  numfdpc: 1\n", "\"dsze\": 76,", "\"nrg\": 3,",
					    "\"ruht\": 1", "\"dsze\": 68,", "\"nrg\": 5,",
					    "\"ruht\": 2", NULL},
			   g_no_rsvd, "the FDP Configurations");
	err |= printed_has(pr_fdp_config, buf, 16 + 76, (const char *[]){"\"dsze\": 76,", NULL},
			   (const char *[]){"\"dsze\": 68,", "rsvd", NULL},
			   "the FDP Configurations read in part");

	// Base 2.4, Figure 342: a Namespace Identification Descriptor of a UUID, NIDL 16
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 0x3, 1);
	put_le(buf, 1, 16, 1);
	for (int i = 0; i < 16; ++i) {
		put_le(buf, 4 + i, 0xa0 + i, 1);
	}
	put_le(buf, 4 + 16, 0xee, 1);
	err |= printed_has(
		pr_nid, buf, 4 + 16 + 4,
		(const char *[]){"  nidt: 3\n", "  nidl: 16\n",
				 "  namespace_identifier: [160, 161, 162, 163, 164, 165, "
				 "166, 167, 168, 169, 170, 171, 172, 173, 174, 175]\n",
				 NULL},
		(const char *[]){"238", "rsvd", NULL}, "the Namespace Identification Descriptor");

	// Zoned Namespace 1.5, Figure 38: a sequential write required zone, implicitly opened
	memset(buf, 0, sizeof(buf));
	put_le(buf, 0, 0x2, 1);
	put_le(buf, 1, 0x2 << 4, 1);
	put_le(buf, 8, 4096, 8);
	put_le(buf, 16, 8192, 8);
	put_le(buf, 24, 8200, 8);
	err |= printed_has(pr_zone, buf, 64,
			   (const char *[]){"  ztattr: {val: 0x2, zt: 0x2}\n",
					    "  zsattr: {val: 0x20, zs: 0x2}\n", "  zcap: 4096\n",
					    "  zslba: 8192\n", "  wp: 8200\n", NULL},
			   g_no_rsvd, "the Zone Descriptor");

	return err ? -EINVAL : 0;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"idfy-offsets",
		"Check the offsets of the identify fields of bits",
		"Check the offsets of the identify fields of bits",
		sub_idfy_offsets,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"idfy-masks",
		"Read identify fields of bits through their masks",
		"Read identify fields of bits through their masks",
		sub_idfy_masks,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"sqe-dwords",
		"Read the submission queue entry through its dwords and the Common Command Format",
		"Read the submission queue entry through its dwords and the Common Command Format",
		sub_sqe_dwords,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"status-masks",
		"Read the completion status through its masks",
		"Read the completion status through its masks",
		sub_status_masks,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"fs-masks",
		"Read the file-system Identify Controller through its masks",
		"Read the file-system Identify Controller through its masks",
		sub_fs_masks,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"pif-reftag",
		"Write and read the reference tag of the protection information formats",
		"Write and read the reference tag of the protection information formats",
		sub_pif_reftag,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"cp-slm-pp",
		"Print CP and SLM identify data and log pages of known bytes",
		"Print Computational Programs and Subsystem Local Memory identify data and log "
		"pages, written at the offsets of their figures, and compare the output",
		sub_cp_slm_pp,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
	{
		"base-zns-pp",
		"Print Base and ZNS structures of known bytes",
		"Print Base and Zoned Namespace identify data, log pages and zone descriptors, "
		"written at the offsets of their figures, and compare the output",
		sub_spec_pp,
		{
			{XNVME_CLI_OPT_NONE, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Exercise the layout of the specification structures",
	.descr_short = "Exercise the layout of the specification structures",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
