/**
 * Prepare the commands of the Computational Programs Command Set from records of their fields
 *
 * Written from the data model of senfd 0.30.0, by toolbox/xnvme_cmd_prep.py;
 * each field is named and placed as the figure it cites gives it. Do not edit:
 * see the contributor docs on producing the command preps.
 *
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * @file libxnvme_cmd_prep_cp.h
 */

#ifndef __LIBXNVME_CMD_PREP_CP_H
#define __LIBXNVME_CMD_PREP_CP_H

#ifdef __cplusplus
extern "C" {
#endif

/** Defined where the preps of the Computational Programs Command Set are declared; a program tests
 * it with `#ifdef` */
#define XNVME_CMD_PREP_CP 1

/**
 * The arguments of xnvme_cmd_prep_cp_execute_program(): the fields of Execute Program
 *
 * See Computational Programs 1.3, 3.2, Figure 15, page 26, PDF page 26.
 *
 * The fields of each dword are from:
 *
 * - CDW2: Computational Programs 1.3, 3.2.1, Figure 16, page 27, PDF page 27
 * - CDW3: Computational Programs 1.3, 3.2.1, Figure 17, page 27, PDF page 27
 * - CDW4: Computational Programs 1.3, 3.2.1, Figure 18, page 27, PDF page 27
 * - CDW10-11: Computational Programs 1.3, 3.2.1, Figure 20, page 27, PDF page 27
 * - CDW12-13: Computational Programs 1.3, 3.2.1, Figure 21, page 27, PDF page 27
 *
 * A later version of the library adds members only at the end. The function takes a member that
 * the record of a program lacks as zero, so zero is the default of every member. The function
 * returns -EINVAL for a reserved member that is not zero.
 */
struct xnvme_cmd_prep_cp_execute_program_args {
	uint32_t nsid;    ///< Namespace Identifier, CDW1
	uint16_t rsid;    ///< Memory Range Set ID, CDW2 bits 31:16
	uint16_t pind;    ///< Program Index, CDW2 bits 15:00
	uint32_t numr;    ///< Number of Memory Ranges, CDW3 bits 31:00
	uint32_t dlen;    ///< DPTR Data Length, CDW4 bits 31:00
	uint64_t cparam1; ///< Parameter Data, CDW10-11 bits 63:00
	uint64_t cparam2; ///< Parameter Data, CDW12-13 bits 63:00
};

/**
 * Prepare 'sqe' as the command Execute Program, opcode 01h, from 'args'
 *
 * Clears the 64 bytes of 'sqe', then writes the opcode and each field of 'args'.
 * The command identifier, MPTR and DPTR are left zero, for xnvme_cmd_pass() or
 * xnvme_cmd_pass_iov() to set. A program calls xnvme_cmd_prep_cp_execute_program(), which passes
 * the size of 'args'.
 *
 * @param sqe The submission queue entry to prepare
 * @recparam args The fields of the command, see ::xnvme_cmd_prep_cp_execute_program_args
 * @param args_nbytes The size of the record that the program was built with
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINVAL when 'sqe'
 * or 'args' is NULL, or 'args_nbytes' is zero or not a multiple of 8; -E2BIG when 'args_nbytes'
 * is larger than the record and the bytes beyond it are not zero.
 *
 * @errno
 */
int
xnvme_cmd_prep_cp_execute_program_sized(union xnvme_cmd_sqe *sqe,
					const struct xnvme_cmd_prep_cp_execute_program_args *args,
					size_t args_nbytes);

/**
 * Prepare 'sqe' as the command Execute Program from 'args', see
 * xnvme_cmd_prep_cp_execute_program_sized()
 *
 * @param sqe The submission queue entry to prepare
 * @param args The fields of the command, see ::xnvme_cmd_prep_cp_execute_program_args
 *
 * @return The return value of xnvme_cmd_prep_cp_execute_program_sized()
 */
static inline int
xnvme_cmd_prep_cp_execute_program(union xnvme_cmd_sqe *sqe,
				  const struct xnvme_cmd_prep_cp_execute_program_args *args)
{
	return xnvme_cmd_prep_cp_execute_program_sized(sqe, args, sizeof(*args));
}

#ifdef __cplusplus
}
#endif

#endif /* __LIBXNVME_CMD_PREP_CP_H */
