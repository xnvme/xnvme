// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Checks for the unit tests in tests/unit
 *
 * meson reports the exit status 77, XNVME_UNIT_SKIP, as skipped.
 */
#ifndef __XNVME_UNIT_H
#define __XNVME_UNIT_H
#include <stdio.h>

#define XNVME_UNIT_SKIP 77

static int g_xnvme_unit_nfailed;

#define XNVME_UNIT_CHECK(cond)                                                    \
	do {                                                                      \
		if (!(cond)) {                                                    \
			printf("FAILED: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_xnvme_unit_nfailed += 1;                                \
		}                                                                 \
	} while (0)

static inline int
xnvme_unit_result(void)
{
	if (g_xnvme_unit_nfailed) {
		printf("FAILED: %d checks\n", g_xnvme_unit_nfailed);
		return 1;
	}

	return 0;
}

#endif
