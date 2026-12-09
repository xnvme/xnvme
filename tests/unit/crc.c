// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * The guard CRCs of protection information, xnvme_crc16_t10dif() and xnvme_crc64_nvme()
 *
 * Each is checked against the check value of its parameters, its CRC of the
 * nine bytes "123456789": 0xD0DB for CRC-16/T10-DIF and 0xAE8B14860A799888
 * for CRC-64/NVME. A CRC computed in two calls, with the first result as the
 * seed of the second, must equal the CRC of the whole, since xnvme_pi.c seeds
 * the guard that way. The build uses ISA-L where it is found and tables of its
 * own otherwise, so the checks apply to whichever this build has.
 */
#include <stdint.h>
#include <string.h>
#include <xnvme_crc.h>
#include <xnvme_unit.h>

int
main(void)
{
	const char *check = "123456789";
	const size_t nbytes = strlen(check);

	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, check, nbytes) == 0xD0DB);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(check, nbytes, 0) == 0xAE8B14860A799888ULL);

	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(xnvme_crc16_t10dif(0, check, 4), check + 4,
					    nbytes - 4) == 0xD0DB);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(check + 4, nbytes - 4, xnvme_crc64_nvme(check, 4, 0)) ==
			 0xAE8B14860A799888ULL);

	return xnvme_unit_result();
}
