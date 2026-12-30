// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * The guard CRCs of protection information, xnvme_crc16_t10dif() and xnvme_crc64_nvme()
 *
 * The nine bytes "123456789" give the check value of each CRC's parameters. The 4 KiB buffers
 * give one logical block, as xnvme_pi.c passes it. For the blocks of zeroes, of 0xFF and of
 * incrementing bytes, the CRC-64 values are those the NVM Command Set specification lists for
 * its 64-bit guard; the values of the last block come from a separate bitwise implementation.
 * xnvme_pi.c seeds a CRC with the result of the previous call, so a CRC in two calls must equal
 * the CRC of the whole.
 *
 * Without ISA-L, xnvme_crc16_t10dif() reads 16 bytes per step through 16 tables, then the
 * remaining bytes one at a time; with ISA-L it calls crc16_t10dif() instead. Tables 0 to 13 are
 * indexed by a data byte, and in the last block every byte position modulo 16 takes all 256
 * values. Tables 15 and 14 are indexed by the first two bytes of a step XORed with the CRC so
 * far, so each row of 16 bytes of the last block is also checked alone, from a CRC of 0, where
 * the first two bytes of the rows take all 256 values. The length less 7 bytes runs the byte-wise
 * loop.
 */
#include <stdint.h>
#include <string.h>
#include <xnvme_crc.h>
#include <xnvme_unit.h>

static uint8_t g_block[4096];

int
main(void)
{
	const char *check = "123456789";
	const size_t nbytes = strlen(check);
	uint32_t rows = 0;

	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, check, nbytes) == 0xD0DB);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(check, nbytes, 0) == 0xAE8B14860A799888ULL);

	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(xnvme_crc16_t10dif(0, check, 4), check + 4,
					    nbytes - 4) == 0xD0DB);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(check + 4, nbytes - 4, xnvme_crc64_nvme(check, 4, 0)) ==
			 0xAE8B14860A799888ULL);

	memset(g_block, 0x00, sizeof(g_block));
	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, g_block, sizeof(g_block)) == 0x0000);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(g_block, sizeof(g_block), 0) == 0x6482D367EB22B64EULL);

	memset(g_block, 0xFF, sizeof(g_block));
	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, g_block, sizeof(g_block)) == 0x8B5D);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(g_block, sizeof(g_block), 0) == 0xC0DDBA7302ECA3ACULL);

	for (size_t i = 0; i < sizeof(g_block); ++i) {
		g_block[i] = (uint8_t)i;
	}
	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, g_block, sizeof(g_block)) == 0x8F6D);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(g_block, sizeof(g_block), 0) == 0x3E729F5F6750449CULL);

	for (size_t i = 0; i < sizeof(g_block); ++i) {
		g_block[i] = (uint8_t)(i / 16 + 17 * (i % 16));
	}
	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, g_block, sizeof(g_block)) == 0xB5F7);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(g_block, sizeof(g_block), 0) == 0xA2210505FFE66021ULL);
	XNVME_UNIT_CHECK(xnvme_crc16_t10dif(0, g_block, sizeof(g_block) - 7) == 0x5210);
	XNVME_UNIT_CHECK(xnvme_crc64_nvme(g_block, sizeof(g_block) - 7, 0) ==
			 0x640A3DC0BF0360A6ULL);

	for (size_t i = 0; i < sizeof(g_block); i += 16) {
		rows = rows * 31 + xnvme_crc16_t10dif(0, g_block + i, 16);
	}
	XNVME_UNIT_CHECK(rows == 0x24F91350);

	return xnvme_unit_result();
}
