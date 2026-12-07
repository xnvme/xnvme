// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Exercise the doorbell offsets
 * =============================
 *
 * Pure arithmetic on a CAP value, checked against offsets worked out from the
 * NVMe base specification, so no device is needed. struct nvme_qpair_info's
 * offsets are the same doorbells, counted from NVME_REG_SQ0TDBL.
 */
#include <xnvme_be_upcie.h>

struct expect {
	uint8_t dstrd;
	uint32_t qid;
	size_t sqtdbl;
	size_t cqhdbl;
	uint32_t cc;
	uint16_t sqe_nbytes;
	uint16_t cqe_nbytes;
};

// CC with IOSQES and IOCQES set to @p sqes and @p cqes
#define CC_ES(sqes, cqes) (((uint32_t)(sqes) << 16) | ((uint32_t)(cqes) << 20))

static const struct expect g_expect[] = {
	{0, 0, 0x1000, 0x1004, CC_ES(6, 4), 64, 16},
	{0, 1, 0x1008, 0x100C, CC_ES(6, 4), 64, 16},
	{1, 1, 0x1010, 0x1018, CC_ES(7, 5), 128, 32},
	{2, 3, 0x1060, 0x1070, CC_ES(6, 4), 64, 16},
	{15, 65535, 0x1000 + ((size_t)131070 << 17), 0x1000 + ((size_t)131071 << 17), CC_ES(6, 4),
	 64, 16},
};

int
main(void)
{
	for (size_t i = 0; i < sizeof(g_expect) / sizeof(*g_expect); ++i) {
		const struct expect *e = &g_expect[i];
		uint64_t cap = (uint64_t)e->dstrd << 32;

		if (nvme_reg_cap_get_dstrd(cap) != e->dstrd) {
			printf("FAILED: CAP(0x%" PRIx64 ") gives dstrd(%u)\n", cap,
			       nvme_reg_cap_get_dstrd(cap));
			return 1;
		}
		if (nvme_reg_sqtdbl(cap, e->qid) != e->sqtdbl) {
			printf("FAILED: dstrd(%u) qid(%u): sqtdbl(0x%zx) != 0x%zx\n", e->dstrd,
			       e->qid, nvme_reg_sqtdbl(cap, e->qid), e->sqtdbl);
			return 1;
		}
		if (nvme_reg_cqhdbl(cap, e->qid) != e->cqhdbl) {
			printf("FAILED: dstrd(%u) qid(%u): cqhdbl(0x%zx) != 0x%zx\n", e->dstrd,
			       e->qid, nvme_reg_cqhdbl(cap, e->qid), e->cqhdbl);
			return 1;
		}
		struct nvme_qpair_info info;
		int err = nvme_qpair_info_init(&info, cap, e->cc, e->qid, 64);
		size_t sqdb = e->sqtdbl - NVME_REG_SQ0TDBL, cqdb = e->cqhdbl - NVME_REG_SQ0TDBL;

		if (cqdb > UINT32_MAX) {
			if (err != -EOVERFLOW) {
				printf("FAILED: dstrd(%u) qid(%u): info err(%d)\n", e->dstrd,
				       e->qid, err);
				return 1;
			}
			continue;
		}
		if (err || (info.qid != e->qid) || (info.depth != 64) ||
		    (info.sqe_nbytes != e->sqe_nbytes) || (info.cqe_nbytes != e->cqe_nbytes) ||
		    (info.sqdb != sqdb) || (info.cqdb != cqdb) || (info.phase != 1) ||
		    info._rsvd[0] || info._rsvd[1]) {
			printf("FAILED: dstrd(%u) qid(%u): info err(%d) sqdb(0x%x) cqdb(0x%x)\n",
			       e->dstrd, e->qid, err, info.sqdb, info.cqdb);
			return 1;
		}
	}

	printf("PASSED: doorbell offsets\n");
	return 0;
}
