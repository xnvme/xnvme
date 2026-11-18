// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_TRANSPORT_BASE_H
#define __INTERNAL_XNVME_TRANSPORT_BASE_H

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <xnvme_be.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>

#include <xnvme_be_state.h>

#ifndef container_of
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#endif

#define TO_TRANSPORT_CTRLR(ctrlr)   ((struct xnvme_transport_ctrlr *)(ctrlr))
#define TO_TRANSPORT_QPAIR(qpair)   ((struct xnvme_transport_qpair *)(qpair))
#define TO_TRANSPORT_DEV_STATE(dev) (&xnvme_be_state(dev)->rdma_state)

#define XNVME_TRANSPORT_ADMIN_QUEUE_ID 0

#define TRANSPORT_ADMINQ_DYNAMIC_CTRLR_ID 0xffff

// The keyed SGL length field is 24 bits wide
#define TRANSPORT_KEYED_SGL_MAX_LEN 0xFFFFFFUL

#define NVME_CMD_CAPSULE_SIZE sizeof(union xnvme_cmd_sqe)
#define NVME_CPL_CAPSULE_SIZE sizeof(struct xnvme_spec_base_completion_queue_entry)

/**
 * The Fabrics Command Type (FCTYPE) of the Fabrics commands that the transport sends, as Base 2.4
 * assigns them; the generated spec headers have the field but not its values
 */
enum xnvme_transport_fctype {
	XNVME_TRANSPORT_FCTYPE_PROPERTY_SET = 0x0,
	XNVME_TRANSPORT_FCTYPE_CONNECT      = 0x1,
	XNVME_TRANSPORT_FCTYPE_PROPERTY_GET = 0x4,
};

/**
 * The values of CC.CSS, the I/O Command Set Selected, as Base 2.4 assigns them; the generated spec
 * headers have the field but not its values
 */
enum xnvme_transport_cc_css {
	XNVME_TRANSPORT_CC_CSS_NVM        = 0x0,
	XNVME_TRANSPORT_CC_CSS_ALL_IO     = 0x6,
	XNVME_TRANSPORT_CC_CSS_ADMIN_ONLY = 0x7,
};

/**
 * Sets PSDT of @sqe to SGLs with MPTR as an address, and its Data Pointer to a Keyed SGL Data
 * Block descriptor of @len bytes at @buf with @key. A NULL @buf and zero @len give the empty
 * descriptor.
 */
static inline void
xnvme_transport_sqe_set_keyed_sgl(union xnvme_cmd_sqe *sqe, void *buf, size_t len, uint32_t key)
{
	struct xnvme_spec_base_keyed_sgl_data_block_descriptor sgl = {0};
	uint64_t sglid                                             = 0;

	sglid = xnvme_bits_set(sglid, XNVME_SPEC_BASE_KEYED_SGL_DATA_BLOCK_DESCRIPTOR_SGLID_SGLDT,
			       XNVME_SPEC_BASE_SGLDT_KEYED_SGL_DATA_BLOCK_DESCRIPTOR);
	sglid = xnvme_bits_set(sglid, XNVME_SPEC_BASE_KEYED_SGL_DATA_BLOCK_DESCRIPTOR_SGLID_SGLDST,
			       XNVME_SPEC_BASE_SGLDST_ADDRESS);

	sgl.addr   = (uintptr_t)buf;
	sgl.len[0] = len & 0xff;
	sgl.len[1] = (len >> 8) & 0xff;
	sgl.len[2] = (len >> 16) & 0xff;
	sgl.key    = key;
	sgl.sglid  = (uint8_t)sglid;

	sqe->common.cdw0 = (uint32_t)xnvme_bits_set(
		sqe->common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_PSDT,
		XNVME_SPEC_BASE_PSDT_SGLS_USED_MPTR_ADDRESS);
	memcpy(&sqe->common.dptr, &sgl, sizeof(sgl));
}

/**
 * Sets the Command Identifier of @sqe
 */
static inline void
xnvme_transport_sqe_set_cid(union xnvme_cmd_sqe *sqe, uint16_t cid)
{
	sqe->common.cdw0 = (uint32_t)xnvme_bits_set(
		sqe->common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_CID, cid);
}

#endif /* __INTERNAL_XNVME_TRANSPORT_BASE_H */
