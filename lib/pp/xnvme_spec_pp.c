// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>

int
xnvme_spec_sqe_fpr(FILE *stream, union xnvme_cmd_sqe *cmd, int opts)
{
	int wrtn = 0;
	uint32_t *cdw = cmd->cdw;

	switch (opts) {
	case XNVME_PR_TERSE:
		wrtn += fprintf(stream, "# ENOSYS: opts(0x%x)", opts);
		return wrtn;

	case XNVME_PR_DEF:
	case XNVME_PR_YAML:
		break;
	}

	wrtn += fprintf(stream, "xnvme_spec_sqe:");

	if (!cmd) {
		wrtn += fprintf(stream, " ~\n");
		return wrtn;
	}

	wrtn += fprintf(stream, "\n");
	switch (opts) {
	case 0x0:
		for (int i = 0; i < 16; ++i) {
			wrtn += fprintf(stream, "  - '" XNVME_I32_FMT "'\n",
					XNVME_I32_TO_STR(cdw[i]));
		}
		break;

	case 0x1:
		for (int i = 0; i < 16; ++i) {
			wrtn += fprintf(stream, "  - %#04" PRIx32 "\n", cdw[i]);
		}
		break;

	case 0x2:
		for (int i = 0; i < 16; ++i) {
			wrtn += fprintf(stream, "  cdw%01d: %#04" PRIx32 "\n", i, cdw[i]);
		}
		break;

	case 0x3:
		wrtn += fprintf(
			stream, "  opc: %#02" PRIx16 "\n",
			(uint16_t)xnvme_bits_get(cmd->common.cdw0,
						 XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC));
		wrtn += fprintf(stream, "  fuse: %#" PRIx64 "\n",
				xnvme_bits_get(cmd->common.cdw0,
					       XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_FUSE));
		wrtn += fprintf(stream, "  psdt: %#" PRIx64 "\n",
				xnvme_bits_get(cmd->common.cdw0,
					       XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_PSDT));
		wrtn += fprintf(
			stream, "  cid: %#04" PRIx16 "\n",
			(uint16_t)xnvme_bits_get(cmd->common.cdw0,
						 XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID));
		wrtn += fprintf(stream, "  nsid: %#04" PRIx32 "\n", cmd->common.nsid);
		wrtn += fprintf(stream, "  cdw2: %#04" PRIx32 "\n", cdw[2]);
		wrtn += fprintf(stream, "  cdw3: %#04" PRIx32 "\n", cdw[3]);
		wrtn += fprintf(stream, "  mptr: %#08" PRIx64 "\n", (uint64_t)cmd->common.mptr);
		wrtn += fprintf(stream, "  prp1: %#08" PRIx64 "\n",
				(uint64_t)cdw[7] << 32 | cdw[6]);
		wrtn += fprintf(stream, "  prp2: %#08" PRIx64 "\n",
				(uint64_t)cdw[9] << 32 | cdw[8]);
		wrtn += fprintf(stream, "  cdw10: %#04" PRIx32 "\n", cdw[10]);
		wrtn += fprintf(stream, "  cdw11: %#04" PRIx32 "\n", cdw[11]);
		wrtn += fprintf(stream, "  cdw12: %#04" PRIx32 "\n", cdw[12]);
		wrtn += fprintf(stream, "  cdw13: %#04" PRIx32 "\n", cdw[13]);
		wrtn += fprintf(stream, "  cdw14: %#04" PRIx32 "\n", cdw[14]);
		wrtn += fprintf(stream, "  cdw15: %#04" PRIx32 "\n", cdw[15]);
		break;
	}

	return wrtn;
}

int
xnvme_spec_sqe_pr(union xnvme_cmd_sqe *cmd, int opts)
{
	return xnvme_spec_sqe_fpr(stdout, cmd, opts);
}

int
xnvme_spec_feat_fpr(FILE *stream, uint8_t fid, uint32_t dw0, int opts)
{
	int wrtn = 0;

	switch (opts) {
	case XNVME_PR_TERSE:
		wrtn += fprintf(stream, "# ENOSYS: opts(0x%x)", opts);
		return wrtn;

	case XNVME_PR_DEF:
	case XNVME_PR_YAML:
		break;
	}

	switch (fid) {
	case XNVME_SPEC_BASE_FEATURE_ERROR_RECOVERY:
		wrtn += fprintf(
			stream, "feat: {dulbe: %" PRIx64 ", tler: %" PRIx64 ")\n",
			xnvme_bits_get(dw0, XNVME_SPEC_BASE_FEATURE_ERROR_RECOVERY_CDW11_DULBE),
			xnvme_bits_get(dw0, XNVME_SPEC_BASE_FEATURE_ERROR_RECOVERY_CDW11_TLER));
		return wrtn;

	case XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD:
		wrtn += fprintf(
			stream,
			"feat: {"
			"tmpth: %" PRIu64 ", tmpsel: 0x%" PRIx64 ", thsel: 0x%" PRIx64 "}\n",
			xnvme_bits_get(dw0,
				       XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD_CDW11_TMPTH),
			xnvme_bits_get(dw0,
				       XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD_CDW11_TMPSEL),
			xnvme_bits_get(dw0,
				       XNVME_SPEC_BASE_FEATURE_TEMPERATURE_THRESHOLD_CDW11_THSEL));
		return wrtn;

	case XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES:
		wrtn += fprintf(
			stream, "feat: { nsqa: %" PRIu16 ", ncqa: %" PRIu16 " }\n",
			(uint16_t)xnvme_bits_get(
				dw0, XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES_CQE_DW0_NSQA),
			(uint16_t)xnvme_bits_get(
				dw0, XNVME_SPEC_BASE_FEATURE_NUMBER_OF_QUEUES_CQE_DW0_NCQA));
		return wrtn;

	case XNVME_SPEC_BASE_FEATURE_FLEXIBLE_DATA_PLACEMENT:
		wrtn += fprintf(
			stream, "feat: { fdpe: %" PRIu64 ", fdpci: %" PRIu64 " }\n",
			xnvme_bits_get(dw0,
				       XNVME_SPEC_BASE_FEATURE_FLEXIBLE_DATA_PLACEMENT_CDW12_FDPE),
			xnvme_bits_get(
				dw0,
				XNVME_SPEC_BASE_FEATURE_FLEXIBLE_DATA_PLACEMENT_CDW12_FDPCIDX));
		return wrtn;

	case XNVME_SPEC_BASE_FEATURE_FLEXIBLE_DATA_PLACEMENT_EVENTS:
		wrtn += fprintf(
			stream, "nevents: %" PRIu64 " }\n",
			xnvme_bits_get(
				dw0,
				XNVME_SPEC_BASE_FEATURE_FLEXIBLE_DATA_PLACEMENT_EVENTS_CQE_DW0_NOET));
		return wrtn;

	case XNVME_SPEC_BASE_FEATURE_ARBITRATION:
	case XNVME_SPEC_BASE_FEATURE_POWER_MANAGEMENT:
	case XNVME_SPEC_BASE_FEATURE_LBA_RANGE_TYPE:
	default:
		wrtn += fprintf(stream, "# ENOSYS: printer not implemented for fid: %" PRIx8, fid);
	}

	return wrtn;
}

int
xnvme_spec_feat_pr(uint8_t fid, uint32_t dw0, int opts)
{
	return xnvme_spec_feat_fpr(stdout, fid, dw0, opts);
}

int
xnvme_spec_feat_fdp_events_fpr(FILE *stream, void *buf, uint32_t dw0, int opts)
{
	int wrtn = 0;

	switch (opts) {
	case XNVME_PR_TERSE:
		wrtn += fprintf(stream, "# ENOSYS: opts(0x%x)", opts);
		return wrtn;

	case XNVME_PR_DEF:
	case XNVME_PR_YAML:
		break;
	}

	for (uint32_t i = 0; i < dw0; i++) {
		struct xnvme_spec_base_supported_fdp_event_descriptor *desc =
			&((struct xnvme_spec_base_supported_fdp_event_descriptor *)buf)[i];
		wrtn += fprintf(
			stream, "{ type: %#" PRIx8 ", event enabled: %" PRIu64 " }\n", desc->fdpet,
			xnvme_bits_get(
				desc->fdpeta,
				XNVME_SPEC_BASE_SUPPORTED_FDP_EVENT_DESCRIPTOR_FDPETA_FDPEE));
		desc += sizeof(struct xnvme_spec_base_supported_fdp_event_descriptor);
	}

	return wrtn;
}

int
xnvme_spec_feat_fdp_events_pr(void *buf, uint32_t dw0, int opts)
{
	return xnvme_spec_feat_fdp_events_fpr(stdout, buf, dw0, opts);
}

int
xnvme_spec_drecv_sar_fpr(FILE *stream, uint32_t dw0, int opts)
{
	int wrtn = 0;

	switch (opts) {
	case XNVME_PR_DEF:
	case XNVME_PR_YAML:
		break;

	case XNVME_PR_TERSE:
		wrtn += fprintf(stream, "# ENOSYS: opts(%x)", opts);
		return wrtn;
	}

	wrtn += fprintf(stream, "xnvme_spec_alloc_resource:");
	wrtn += fprintf(stream, "\n");
	wrtn += fprintf(
		stream, "  nsa: %" PRIu64 "\n",
		xnvme_bits_get(dw0,
			       XNVME_SPEC_ADMIN_DIRECTIVE_RECEIVE_ALLOCATE_RESOURCES_CQE_DW0_NSA));

	return wrtn;
}

int
xnvme_spec_drecv_sar_pr(uint32_t dw0, int opts)
{
	return xnvme_spec_drecv_sar_fpr(stdout, dw0, opts);
}
