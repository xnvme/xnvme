/**
 * Prepare the commands of the SLM Command Set from records of their fields
 *
 * Written from the data model of senfd 0.30.0, by toolbox/xnvme_cmd_prep.py;
 * each field is named and placed as the figure it cites gives it. Do not edit:
 * see the contributor docs on producing the command preps.
 *
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * @file libxnvme_cmd_prep_slm.h
 */

#ifndef __LIBXNVME_CMD_PREP_SLM_H
#define __LIBXNVME_CMD_PREP_SLM_H

#ifdef __cplusplus
extern "C" {
#endif

/** Defined where the preps of the SLM Command Set are declared; a program tests it with `#ifdef`
 */
#define XNVME_CMD_PREP_SLM 1

/**
 * The arguments of xnvme_cmd_prep_slm_memory_copy(): the fields of Memory Copy
 *
 * See Subsystem Local Memory 1.3, 3.2, Figure 7, page 15, PDF page 15.
 *
 * The fields of each dword are from:
 *
 * - CDW2-3: Subsystem Local Memory 1.3, 3.2.1, Figure 9, page 16, PDF page 16
 * - CDW10-11: Subsystem Local Memory 1.3, 3.2.1, Figure 10, page 17, PDF page 17
 * - CDW12: Subsystem Local Memory 1.3, 3.2.1, Figure 11, page 17, PDF page 17
 *
 * A later version of the library adds members only at the end. The function takes a member that
 * the record of a program lacks as zero, so zero is the default of every member. The function
 * returns -EINVAL for a reserved member that is not zero.
 */
struct xnvme_cmd_prep_slm_memory_copy_args {
	uint32_t nsid;     ///< Namespace Identifier, CDW1
	uint8_t rsvd4[4];  ///< Reserved
	uint64_t len;      ///< Length, CDW2-3 bits 63:00
	uint64_t sdaddr;   ///< Starting Destination Address, CDW10-11 bits 63:00
	uint8_t desfmt;    ///< Descriptor Format, CDW12 bits 11:08
	uint8_t nr;        ///< Number of Ranges, CDW12 bits 07:00
	uint8_t rsvd26[6]; ///< Reserved
};

/**
 * Prepare 'sqe' as the command Memory Copy, opcode 01h, from 'args'
 *
 * Clears the 64 bytes of 'sqe', then writes the opcode and each field of 'args'.
 * The command identifier, MPTR and DPTR are left zero, for xnvme_cmd_pass() or
 * xnvme_cmd_pass_iov() to set. A program calls xnvme_cmd_prep_slm_memory_copy(), which passes the
 * size of 'args'.
 *
 * @param sqe The submission queue entry to prepare
 * @recparam args The fields of the command, see ::xnvme_cmd_prep_slm_memory_copy_args
 * @param args_nbytes The size of the record that the program was built with
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINVAL when 'sqe'
 * or 'args' is NULL, 'args_nbytes' is zero or not a multiple of 8, a reserved byte is not zero,
 * or a value does not fit its field; -E2BIG when 'args_nbytes' is larger than the record and
 * the bytes beyond it are not zero.
 *
 * @errno
 */
int
xnvme_cmd_prep_slm_memory_copy_sized(union xnvme_cmd_sqe *sqe,
				     const struct xnvme_cmd_prep_slm_memory_copy_args *args,
				     size_t args_nbytes);

/**
 * Prepare 'sqe' as the command Memory Copy from 'args', see xnvme_cmd_prep_slm_memory_copy_sized()
 *
 * @param sqe The submission queue entry to prepare
 * @param args The fields of the command, see ::xnvme_cmd_prep_slm_memory_copy_args
 *
 * @return The return value of xnvme_cmd_prep_slm_memory_copy_sized()
 */
static inline int
xnvme_cmd_prep_slm_memory_copy(union xnvme_cmd_sqe *sqe,
			       const struct xnvme_cmd_prep_slm_memory_copy_args *args)
{
	return xnvme_cmd_prep_slm_memory_copy_sized(sqe, args, sizeof(*args));
}

/**
 * The arguments of xnvme_cmd_prep_slm_memory_read(): the fields of Memory Read
 *
 * See Subsystem Local Memory 1.3, 3.2, Figure 7, page 15, PDF page 15.
 *
 * The fields of each dword are from:
 *
 * - CDW10-11: Subsystem Local Memory 1.3, 3.2.3, Figure 21, page 23, PDF page 23
 * - CDW12: Subsystem Local Memory 1.3, 3.2.3, Figure 22, page 23, PDF page 23
 *
 * A later version of the library adds members only at the end. The function takes a member that
 * the record of a program lacks as zero, so zero is the default of every member. The function
 * returns -EINVAL for a reserved member that is not zero.
 */
struct xnvme_cmd_prep_slm_memory_read_args {
	uint32_t nsid;     ///< Namespace Identifier, CDW1
	uint8_t rsvd4[4];  ///< Reserved
	uint64_t sb;       ///< Starting Byte, CDW10-11 bits 63:00
	uint32_t rl;       ///< Read Length, CDW12 bits 31:00
	uint8_t rsvd20[4]; ///< Reserved
};

/**
 * Prepare 'sqe' as the command Memory Read, opcode 02h, from 'args'
 *
 * Clears the 64 bytes of 'sqe', then writes the opcode and each field of 'args'.
 * The command identifier, MPTR and DPTR are left zero, for xnvme_cmd_pass() or
 * xnvme_cmd_pass_iov() to set. A program calls xnvme_cmd_prep_slm_memory_read(), which passes the
 * size of 'args'.
 *
 * @param sqe The submission queue entry to prepare
 * @recparam args The fields of the command, see ::xnvme_cmd_prep_slm_memory_read_args
 * @param args_nbytes The size of the record that the program was built with
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINVAL when 'sqe'
 * or 'args' is NULL, 'args_nbytes' is zero or not a multiple of 8, or a reserved byte is not
 * zero; -E2BIG when 'args_nbytes' is larger than the record and the bytes beyond it are not
 * zero.
 *
 * @errno
 */
int
xnvme_cmd_prep_slm_memory_read_sized(union xnvme_cmd_sqe *sqe,
				     const struct xnvme_cmd_prep_slm_memory_read_args *args,
				     size_t args_nbytes);

/**
 * Prepare 'sqe' as the command Memory Read from 'args', see xnvme_cmd_prep_slm_memory_read_sized()
 *
 * @param sqe The submission queue entry to prepare
 * @param args The fields of the command, see ::xnvme_cmd_prep_slm_memory_read_args
 *
 * @return The return value of xnvme_cmd_prep_slm_memory_read_sized()
 */
static inline int
xnvme_cmd_prep_slm_memory_read(union xnvme_cmd_sqe *sqe,
			       const struct xnvme_cmd_prep_slm_memory_read_args *args)
{
	return xnvme_cmd_prep_slm_memory_read_sized(sqe, args, sizeof(*args));
}

/**
 * The arguments of xnvme_cmd_prep_slm_memory_fill(): the fields of Memory Fill
 *
 * See Subsystem Local Memory 1.3, 3.2, Figure 7, page 15, PDF page 15.
 *
 * The fields of each dword are from:
 *
 * - CDW10-11: Subsystem Local Memory 1.3, 3.2.2, Figure 18, page 22, PDF page 22
 * - CDW12: Subsystem Local Memory 1.3, 3.2.2, Figure 19, page 23, PDF page 23
 *
 * A later version of the library adds members only at the end. The function takes a member that
 * the record of a program lacks as zero, so zero is the default of every member. The function
 * returns -EINVAL for a reserved member that is not zero.
 */
struct xnvme_cmd_prep_slm_memory_fill_args {
	uint32_t nsid;     ///< Namespace Identifier, CDW1
	uint8_t rsvd4[4];  ///< Reserved
	uint64_t sb;       ///< Starting Byte, CDW10-11 bits 63:00
	uint32_t fl;       ///< Fill Length, CDW12 bits 31:00
	uint8_t rsvd20[4]; ///< Reserved
};

/**
 * Prepare 'sqe' as the command Memory Fill, opcode 04h, from 'args'
 *
 * Clears the 64 bytes of 'sqe', then writes the opcode and each field of 'args'.
 * The command identifier, MPTR and DPTR are left zero, for xnvme_cmd_pass() or
 * xnvme_cmd_pass_iov() to set. A program calls xnvme_cmd_prep_slm_memory_fill(), which passes the
 * size of 'args'.
 *
 * @param sqe The submission queue entry to prepare
 * @recparam args The fields of the command, see ::xnvme_cmd_prep_slm_memory_fill_args
 * @param args_nbytes The size of the record that the program was built with
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINVAL when 'sqe'
 * or 'args' is NULL, 'args_nbytes' is zero or not a multiple of 8, or a reserved byte is not
 * zero; -E2BIG when 'args_nbytes' is larger than the record and the bytes beyond it are not
 * zero.
 *
 * @errno
 */
int
xnvme_cmd_prep_slm_memory_fill_sized(union xnvme_cmd_sqe *sqe,
				     const struct xnvme_cmd_prep_slm_memory_fill_args *args,
				     size_t args_nbytes);

/**
 * Prepare 'sqe' as the command Memory Fill from 'args', see xnvme_cmd_prep_slm_memory_fill_sized()
 *
 * @param sqe The submission queue entry to prepare
 * @param args The fields of the command, see ::xnvme_cmd_prep_slm_memory_fill_args
 *
 * @return The return value of xnvme_cmd_prep_slm_memory_fill_sized()
 */
static inline int
xnvme_cmd_prep_slm_memory_fill(union xnvme_cmd_sqe *sqe,
			       const struct xnvme_cmd_prep_slm_memory_fill_args *args)
{
	return xnvme_cmd_prep_slm_memory_fill_sized(sqe, args, sizeof(*args));
}

/**
 * The arguments of xnvme_cmd_prep_slm_memory_write(): the fields of Memory Write
 *
 * See Subsystem Local Memory 1.3, 3.2, Figure 7, page 15, PDF page 15.
 *
 * The fields of each dword are from:
 *
 * - CDW10-11: Subsystem Local Memory 1.3, 3.2.4, Figure 24, page 24, PDF page 24
 * - CDW12: Subsystem Local Memory 1.3, 3.2.4, Figure 25, page 24, PDF page 24
 *
 * A later version of the library adds members only at the end. The function takes a member that
 * the record of a program lacks as zero, so zero is the default of every member. The function
 * returns -EINVAL for a reserved member that is not zero.
 */
struct xnvme_cmd_prep_slm_memory_write_args {
	uint32_t nsid;     ///< Namespace Identifier, CDW1
	uint8_t rsvd4[4];  ///< Reserved
	uint64_t sb;       ///< Starting Byte, CDW10-11 bits 63:00
	uint32_t wl;       ///< Write Length, CDW12 bits 31:00
	uint8_t rsvd20[4]; ///< Reserved
};

/**
 * Prepare 'sqe' as the command Memory Write, opcode 05h, from 'args'
 *
 * Clears the 64 bytes of 'sqe', then writes the opcode and each field of 'args'.
 * The command identifier, MPTR and DPTR are left zero, for xnvme_cmd_pass() or
 * xnvme_cmd_pass_iov() to set. A program calls xnvme_cmd_prep_slm_memory_write(), which passes the
 * size of 'args'.
 *
 * @param sqe The submission queue entry to prepare
 * @recparam args The fields of the command, see ::xnvme_cmd_prep_slm_memory_write_args
 * @param args_nbytes The size of the record that the program was built with
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINVAL when 'sqe'
 * or 'args' is NULL, 'args_nbytes' is zero or not a multiple of 8, or a reserved byte is not
 * zero; -E2BIG when 'args_nbytes' is larger than the record and the bytes beyond it are not
 * zero.
 *
 * @errno
 */
int
xnvme_cmd_prep_slm_memory_write_sized(union xnvme_cmd_sqe *sqe,
				      const struct xnvme_cmd_prep_slm_memory_write_args *args,
				      size_t args_nbytes);

/**
 * Prepare 'sqe' as the command Memory Write from 'args', see
 * xnvme_cmd_prep_slm_memory_write_sized()
 *
 * @param sqe The submission queue entry to prepare
 * @param args The fields of the command, see ::xnvme_cmd_prep_slm_memory_write_args
 *
 * @return The return value of xnvme_cmd_prep_slm_memory_write_sized()
 */
static inline int
xnvme_cmd_prep_slm_memory_write(union xnvme_cmd_sqe *sqe,
				const struct xnvme_cmd_prep_slm_memory_write_args *args)
{
	return xnvme_cmd_prep_slm_memory_write_sized(sqe, args, sizeof(*args));
}

#ifdef __cplusplus
}
#endif

#endif /* __LIBXNVME_CMD_PREP_SLM_H */
