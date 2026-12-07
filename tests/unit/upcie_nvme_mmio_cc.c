// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Exercise the Controller Configuration accessors
 * ===============================================
 *
 * Each field set alone, at its largest value, must occupy the bits of its mask
 * in NVMe Base 2.4, Figure 41, and read back through its getter, while every
 * other getter reads zero.
 */
#include <xnvme_be_upcie.h>

struct field {
	const char *name;
	uint32_t mask;
	uint32_t (*set)(uint32_t, uint8_t);
	uint8_t (*get)(uint32_t);
};

static const struct field g_fields[] = {
	{"en", 0x1, nvme_reg_cc_set_en, nvme_reg_cc_get_en},
	{"css", 0x70, nvme_reg_cc_set_css, nvme_reg_cc_get_css},
	{"mps", 0x780, nvme_reg_cc_set_mps, nvme_reg_cc_get_mps},
	{"ams", 0x3800, nvme_reg_cc_set_ams, nvme_reg_cc_get_ams},
	{"shn", 0xc000, nvme_reg_cc_set_shn, nvme_reg_cc_get_shn},
	{"iosqes", 0xf0000, nvme_reg_cc_set_iosqes, nvme_reg_cc_get_iosqes},
	{"iocqes", 0xf00000, nvme_reg_cc_set_iocqes, nvme_reg_cc_get_iocqes},
};

#define NFIELDS (sizeof(g_fields) / sizeof(*g_fields))

int
main(void)
{
	for (size_t i = 0; i < NFIELDS; ++i) {
		const struct field *f = &g_fields[i];
		uint8_t max = f->mask >> __builtin_ctz(f->mask);
		uint32_t cc = f->set(0, max);

		if (cc != f->mask) {
			printf("FAILED: %s set to %u gives CC(0x%x), not 0x%x\n", f->name, max, cc,
			       f->mask);
			return 1;
		}
		for (size_t j = 0; j < NFIELDS; ++j) {
			uint8_t want = (i == j) ? max : 0;

			if (g_fields[j].get(cc) != want) {
				printf("FAILED: CC(0x%x) reads %s(%u), not %u\n", cc,
				       g_fields[j].name, g_fields[j].get(cc), want);
				return 1;
			}
		}
	}

	printf("PASSED: CC accessors\n");
	return 0;
}
