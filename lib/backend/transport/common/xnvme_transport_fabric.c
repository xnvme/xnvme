// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

#include <xnvme_transport_base.h>
#include <xnvme_transport_debug.h>
#include <xnvme_transport_ctrlr.h>
#include <xnvme_transport_qpair.h>
#include <xnvme_transport_fabric.h>

#define TRANSPORT_DEBUG_CATEGORY TRANSPORT_DEBUG_CATEGORY_FABRICS

// Transport fabric timing constants
// CAP.TO is in units of 500 ms, fall back to 5 seconds when the controller reports 0
#define TRANSPORT_FABRIC_CAP_TO_UNIT_NS (500ULL * 1000000ULL)
#define TRANSPORT_FABRIC_READY_TIMEOUT_NS (5ULL * 1000000000ULL)

// The bits of AUTHREQ and IATTR in the Connect response; the generated spec headers have SCS only
#define TRANSPORT_FABRIC_CONNECT_AUTHREQ_ATR 0x2
#define TRANSPORT_FABRIC_CONNECT_AUTHREQ_ASCR 0x4
#define TRANSPORT_FABRIC_CONNECT_IATTR_IPS 0x1

// Minimum retry interval for ready state in nanoseconds, 100us min, 5ms max
#define TRANSPORT_FABRIC_RETRY_MIN_NS (100ULL * 1000ULL)
#define TRANSPORT_FABRIC_READY_MAX_NS (5ULL * 1000000ULL)

#define RETRY_CLAMP(val, max) ((val) > (max) ? (max) : (val))

#define TRANSPORT_FABRIC_HOSTNQN_UUID_BASE "nqn.2014-08.org.nvmexpress:uuid:"

// Used only when the kernel cannot provide random bytes for the per-process host identity
#define TRANSPORT_FABRIC_FALLBACK_HOSTNQN \
	TRANSPORT_FABRIC_HOSTNQN_UUID_BASE "4f6b0c94-cafe-4ab6-a011-fef3f2678ffd"

#define TRANSPORT_FABRIC_UUID_STR_LEN 36
#define TRANSPORT_FABRIC_HOSTNQN_UUID_PREFIX ":uuid:"

/*
 * Per-process default host identity, as in SPDK: a random UUID generated once, used as HOSTID
 * and embedded in the default host NQN, so every Connect from this process carries the same
 * identity.
 */
static pthread_once_t g_transport_fabric_host_once = PTHREAD_ONCE_INIT;
static uint8_t g_transport_fabric_hostid[16];
static char g_transport_fabric_hostnqn[sizeof(TRANSPORT_FABRIC_HOSTNQN_UUID_BASE) +
				       TRANSPORT_FABRIC_UUID_STR_LEN];

/**
 * Parses the canonical text form of a UUID, "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", into its 16
 * bytes in RFC 4122 (big-endian) order, the order used for HOSTID. @str may continue after the
 * UUID, so it can point into a larger string.
 */
static int
_transport_fabric_uuid_parse(const char *str, uint8_t uuid[16])
{
	// sscanf() also accepts a sign or whitespace in a %x field, so check the format first
	for (int i = 0; i < TRANSPORT_FABRIC_UUID_STR_LEN; ++i) {
		bool dash = (i == 8 || i == 13 || i == 18 || i == 23);

		if (dash ? str[i] != '-' : !isxdigit((unsigned char)str[i])) {
			return -EINVAL;
		}
	}

	return sscanf(str,
		      "%2hhx%2hhx%2hhx%2hhx-%2hhx%2hhx-%2hhx%2hhx-%2hhx%2hhx-"
		      "%2hhx%2hhx%2hhx%2hhx%2hhx%2hhx",
		      &uuid[0], &uuid[1], &uuid[2], &uuid[3], &uuid[4], &uuid[5], &uuid[6],
		      &uuid[7], &uuid[8], &uuid[9], &uuid[10], &uuid[11], &uuid[12], &uuid[13],
		      &uuid[14], &uuid[15]) == 16
		       ? 0
		       : -EINVAL;
}

/**
 * Derives HOSTID from a host NQN of the form "nqn.2014-08.org.nvmexpress:uuid:<UUID>", the same
 * convention as nvme-cli, where the host identifier is the UUID of the host NQN.
 */
static int
_transport_fabric_hostid_from_hostnqn(const char *hostnqn, uint8_t hostid[16])
{
	const char *uuid = strstr(hostnqn, TRANSPORT_FABRIC_HOSTNQN_UUID_PREFIX);

	if (!uuid) {
		return -EINVAL;
	}
	uuid += strlen(TRANSPORT_FABRIC_HOSTNQN_UUID_PREFIX);

	if (strlen(uuid) != TRANSPORT_FABRIC_UUID_STR_LEN) {
		return -EINVAL;
	}

	return _transport_fabric_uuid_parse(uuid, hostid);
}

// Generates a random (version 4, RFC 4122 variant) UUID
static int
_transport_fabric_uuid_generate(uint8_t uuid[16])
{
	ssize_t nbytes;

	do {
		nbytes = getrandom(uuid, 16, 0);
	} while (nbytes < 0 && errno == EINTR);

	if (nbytes != 16) {
		return nbytes < 0 ? -errno : -EIO;
	}

	uuid[6] = (uuid[6] & 0x0f) | 0x40;
	uuid[8] = (uuid[8] & 0x3f) | 0x80;

	return 0;
}

static void
_transport_fabric_host_init(void)
{
	const uint8_t *id = g_transport_fabric_hostid;

	if (_transport_fabric_uuid_generate(g_transport_fabric_hostid)) {
		TRANSPORT_WARN("WARN: cannot generate a host UUID, using a fixed host identity");
		snprintf(g_transport_fabric_hostnqn, sizeof(g_transport_fabric_hostnqn), "%s",
			 TRANSPORT_FABRIC_FALLBACK_HOSTNQN);
		_transport_fabric_hostid_from_hostnqn(g_transport_fabric_hostnqn,
						      g_transport_fabric_hostid);
		return;
	}

	snprintf(g_transport_fabric_hostnqn, sizeof(g_transport_fabric_hostnqn),
		 "%s%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 TRANSPORT_FABRIC_HOSTNQN_UUID_BASE, id[0], id[1], id[2], id[3], id[4], id[5],
		 id[6], id[7], id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);

	TRANSPORT_DEBUG("INFO: default hostnqn: %s", g_transport_fabric_hostnqn);
}

// Writes the Fabrics command of @sqe_nbytes bytes at @fsqe into @ctx, with an empty keyed SGL
static inline void
_transport_fabric_cmd_init(struct xnvme_cmd_ctx *ctx, const void *fsqe, size_t sqe_nbytes)
{
	memcpy(&ctx->cmd, fsqe, sqe_nbytes);
	ctx->cmd.common.cdw0 = (uint32_t)xnvme_bits_set(
		ctx->cmd.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
		XNVME_SPEC_FABRICS_FABRICS_OPCODE);
	xnvme_transport_sqe_set_keyed_sgl(&ctx->cmd, NULL, 0, 0);
}

static inline void
_transport_fabric_handle_connect(struct xnvme_transport_qpair *qpair,
				 struct xnvme_spec_base_completion_queue_entry *cpl)
{
	struct xnvme_spec_base_connect_response rsp;
	uint8_t sc = xnvme_bits_get(cpl->status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC);
	uint8_t sct =
		xnvme_bits_get(cpl->status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT);
	uint16_t cntlid, authreq;

	memcpy(&rsp, cpl, sizeof(rsp));

	if (sc != 0) {
		TRANSPORT_ERROR("FAILED: Fabric Connect rejected, sc: %u sct: %u", sc, sct);
		if (sct == XNVME_SPEC_BASE_STATUS_CODE_TYPE_COMMAND_SPECIFIC_STATUS &&
		    sc == XNVME_SPEC_BASE_COMMAND_SPECIFIC_FABRICS_STATUS_CONNECT_INVALID_PARAMETERS) {
			// SCS holds the Invalid Parameter Offset in bits 15:0 and IATTR in 23:16
			TRANSPORT_ERROR(
				"FAILED: invalid parameter, ipo: %u ips: %u",
				(unsigned)(rsp.scs & 0xffff),
				(unsigned)((rsp.scs >> 16) & TRANSPORT_FABRIC_CONNECT_IATTR_IPS));
		}
		xnvme_transport_debug_print_cpl_error_code(cpl);
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
		return;
	}

	// On success, SCS holds the Controller ID in bits 15:0 and AUTHREQ in 31:16
	cntlid = rsp.scs & 0xffff;
	authreq = rsp.scs >> 16;

	// Authentication is not supported yet, return error if required
	if (authreq & TRANSPORT_FABRIC_CONNECT_AUTHREQ_ASCR) {
		TRANSPORT_ERROR("ERROR: Fabric Connect accepted, but authentication is "
				"required (ascr=1)");
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
	} else if (authreq & TRANSPORT_FABRIC_CONNECT_AUTHREQ_ATR) {
		TRANSPORT_ERROR("ERROR: Fabric Connect accepted, but authentication is "
				"required (atr=1)");
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
	} else {
		qpair->attr.cntlid = cntlid;
		TRANSPORT_DEBUG("INFO: Fabric Connect accepted, cntlid: %u", qpair->attr.cntlid);
		qpair->state = XNVME_TRANSPORT_QPAIR_STATE_READY;
	}

	return;
}

static int
_transport_fabric_prop_get(struct xnvme_transport_qpair *admin_qpair, uint32_t property,
			   bool is_8byte, uint64_t *value)
{
	struct xnvme_spec_base_property_get_command_submission_queue_entry fsqe = {
		.fctype = XNVME_TRANSPORT_FCTYPE_PROPERTY_GET,
		.attrib = is_8byte ? XNVME_SPEC_BASE_PRS_8_BYTES : XNVME_SPEC_BASE_PRS_4_BYTES,
		.ofst = htole32(property),
	};
	struct xnvme_spec_base_property_get_response rsp;
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(admin_qpair->dev, &ctx);
	_transport_fabric_cmd_init(&ctx, &fsqe, sizeof(fsqe));

	err = xnvme_transport_qpair_submit_sync(admin_qpair, &ctx);
	if (err) {
		TRANSPORT_ERROR("FAILED: property get 0x%x, err: %d", property, err);
		return err;
	}

	if (xnvme_bits_get(ctx.cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC)) {
		TRANSPORT_ERROR("FAILED: property get 0x%x, sc: 0x%" PRIx64 ", sct: 0x%" PRIx64,
				property,
				xnvme_bits_get(ctx.cpl.status,
					       XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
				xnvme_bits_get(ctx.cpl.status,
					       XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		return -EIO;
	}

	memcpy(&rsp, &ctx.cpl, sizeof(rsp));
	*value = is_8byte ? rsp.value : (uint32_t)rsp.value;

	return 0;
}

static inline int
_transport_fabric_prop_get32(struct xnvme_transport_qpair *admin_qpair, uint32_t property,
			     uint32_t *value)
{
	uint64_t value64 = 0;
	int err;

	err = _transport_fabric_prop_get(admin_qpair, property, false, &value64);
	*value = (uint32_t)value64;

	return err;
}

static inline int
_transport_fabric_prop_get64(struct xnvme_transport_qpair *admin_qpair, uint32_t property,
			     uint64_t *value)
{
	return _transport_fabric_prop_get(admin_qpair, property, true, value);
}

static int
_transport_fabric_prop_set32(struct xnvme_transport_qpair *admin_qpair, uint32_t property,
			     uint32_t value)
{
	struct xnvme_spec_base_property_set_command_submission_queue_entry fsqe = {
		.fctype = XNVME_TRANSPORT_FCTYPE_PROPERTY_SET,
		.attrib = XNVME_SPEC_BASE_PUS_4_BYTES,
		.ofst = property,
		.value = value,
	};
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(admin_qpair->dev, &ctx);
	_transport_fabric_cmd_init(&ctx, &fsqe, sizeof(fsqe));

	err = xnvme_transport_qpair_submit_sync(admin_qpair, &ctx);
	if (err) {
		TRANSPORT_ERROR("FAILED: property set 0x%x, err: %d", property, err);
		return err;
	}

	if (xnvme_bits_get(ctx.cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC)) {
		TRANSPORT_ERROR("FAILED: property set 0x%x, sc: 0x%" PRIx64 ", sct: 0x%" PRIx64,
				property,
				xnvme_bits_get(ctx.cpl.status,
					       XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
				xnvme_bits_get(ctx.cpl.status,
					       XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		xnvme_transport_print_completion(&ctx.cpl);
		return -EIO;
	}

	return 0;
}

static inline void
_transport_fabric_connect_data_init(struct xnvme_transport_qpair *qpair, void *buf)
{
	struct xnvme_spec_base_connect_command_data *data = buf;
	const char *hostnqn;

	memset(data, 0, sizeof(*data));

	data->cntlid = qpair->attr.cntlid;

	if (strlen(qpair->dev->ident.subnqn) == 0) {
		snprintf((char *)data->subnqn, sizeof(data->subnqn), "%s", XNVME_DISCOVERY_NQN);
	} else {
		snprintf((char *)data->subnqn, sizeof(data->subnqn), "%s",
			 qpair->dev->ident.subnqn);
	}

	pthread_once(&g_transport_fabric_host_once, _transport_fabric_host_init);

	// Without a user host NQN, use the per-process identity
	hostnqn = qpair->dev->opts.hostnqn[0] ? qpair->dev->opts.hostnqn
					      : g_transport_fabric_hostnqn;
	snprintf((char *)data->hostnqn, sizeof(data->hostnqn), "%s", hostnqn);

	// A user host NQN carrying a UUID supplies HOSTID, as with nvme-cli; otherwise, as in
	// SPDK, the per-process HOSTID is used
	if (_transport_fabric_hostid_from_hostnqn(hostnqn, data->hostid)) {
		memcpy(data->hostid, g_transport_fabric_hostid, sizeof(data->hostid));
	}

	TRANSPORT_DEBUG("INFO: Fabric connect data initialized with subnqn: %s, hostnqn: %s, "
			"cntlid: %u",
			data->subnqn, data->hostnqn, data->cntlid);
}

int
xnvme_transport_fabric_connect(struct xnvme_transport_qpair *qpair)
{
	struct xnvme_spec_base_connect_command_submission_queue_entry fsqe = {
		.fctype = XNVME_TRANSPORT_FCTYPE_CONNECT,
		.qid = qpair->attr.qid,
		// SQSIZE is 0's based, the minimum qsize of 2 keeps it valid for an I/O queue
		.sqsize = qpair->attr.qsize - 1,
		.cattr = XNVME_SPEC_BASE_CONNECT_COMMAND_SUBMISSION_QUEUE_ENTRY_CATTR_INDIVIOQDELS,
	};
	struct xnvme_spec_base_connect_command_data *connect_data;
	struct xnvme_cmd_ctx ctx = {0};
	void *handle = NULL;
	void *buffer = NULL;
	uint32_t rkey = 0;
	int err;

	buffer = xnvme_buf_virt_alloc(0x1000, sizeof(*connect_data));
	if (!buffer) {
		TRANSPORT_ERROR("FAILED: xnvme_buf_virt_alloc() for connect_data");
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
		return -ENOMEM;
	}

	err = xnvme_transport_ctrlr_reg(qpair->ctrlr, buffer, sizeof(*connect_data), &handle,
					&rkey);
	if (err) {
		TRANSPORT_ERROR("FAILED: ctrlr_reg() for connect_data");
		err = -EIO;
		goto free_data_buffer;
	}
	TRANSPORT_DEBUG(
		"INFO: Fabric connect data buffer allocated at %p, size: %zu, rkey: %" PRIu32,
		buffer, sizeof(*connect_data), rkey);

	// RECFMT, KATO and NVMSETID stay zero: record format 0, no keep-alive, the default NVM set
	xnvme_dev_get_cmd_ctx(qpair->dev, &ctx);
	_transport_fabric_cmd_init(&ctx, &fsqe, sizeof(fsqe));

	_transport_fabric_connect_data_init(qpair, buffer);

	xnvme_transport_sqe_set_keyed_sgl(&ctx.cmd, buffer, sizeof(*connect_data), rkey);

	err = xnvme_transport_qpair_submit_sync(qpair, &ctx);
	if (err) {
		TRANSPORT_ERROR("FAILED: qpair_submit_sync() for Fabric Connect, err: %d", err);
		XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
		goto dereg_data_buffer;
	}

	TRANSPORT_DEBUG("INFO: Handling fabric connect completion");
	xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY_FABRICS, &ctx.cpl, sizeof(ctx.cpl));
	_transport_fabric_handle_connect(qpair, &ctx.cpl);

	if (qpair->state == XNVME_TRANSPORT_QPAIR_STATE_ERROR) {
		TRANSPORT_ERROR("FAILED: QPair in error state after fabric connect");
		err = -ECONNREFUSED;
		goto dereg_data_buffer;
	}

	xnvme_transport_ctrlr_dereg(qpair->ctrlr, handle);

	xnvme_buf_virt_free(buffer);
	return 0;

dereg_data_buffer:
	xnvme_transport_ctrlr_dereg(qpair->ctrlr, handle);
free_data_buffer:
	xnvme_buf_virt_free(buffer);
	XNVME_TRANSPORT_QPAIR_SET_STATE_ERROR(qpair);
	return err;
}

static inline void
_transport_sleep_ns(uint64_t ns)
{
	struct timespec ts;
	ts.tv_sec = ns / 1000000000;
	ts.tv_nsec = ns % 1000000000;
	nanosleep(&ts, NULL);
}

// Polls CSTS.RDY until it equals @rdy, backing off exponentially, or fails with -ETIMEDOUT
static int
_transport_fabric_wait_ready(struct xnvme_transport_qpair *admin_qpair, bool rdy,
			     uint64_t timeout_ns, uint32_t *csts)
{
	uint64_t start = _xnvme_timer_clock_sample();
	uint64_t interval = TRANSPORT_FABRIC_RETRY_MIN_NS;
	int err;

	for (;;) {
		uint64_t elapsed;

		err = _transport_fabric_prop_get32(
			admin_qpair, offsetof(struct xnvme_spec_base_registers, csts), csts);
		if (err) {
			return err;
		}

		if (!!xnvme_bits_get(*csts, XNVME_SPEC_BASE_REGISTERS_CSTS_RDY) == rdy) {
			return 0;
		}

		elapsed = _xnvme_timer_clock_sample() - start;
		if (elapsed > timeout_ns) {
			TRANSPORT_ERROR("FAILED: CSTS.RDY not %u after %" PRIu64 " ns", rdy,
					elapsed);
			return -ETIMEDOUT;
		}

		_transport_sleep_ns(interval);
		interval = RETRY_CLAMP(interval * 2, TRANSPORT_FABRIC_READY_MAX_NS);
	}
}

static inline uint64_t
_transport_calculate_timeout(uint64_t cap)
{
	uint64_t to = xnvme_bits_get(cap, XNVME_SPEC_BASE_REGISTERS_CAP_TO);
	uint64_t timeout_ns =
		to ? to * TRANSPORT_FABRIC_CAP_TO_UNIT_NS : TRANSPORT_FABRIC_READY_TIMEOUT_NS;
	timeout_ns = timeout_ns < TRANSPORT_FABRIC_READY_TIMEOUT_NS
			     ? TRANSPORT_FABRIC_READY_TIMEOUT_NS
			     : timeout_ns;
	return timeout_ns;
}

static inline int
_transport_calculate_css(uint64_t cap, uint32_t *cc)
{
	// CAP.CSS, bits 44:37, holds NCSS in bit 0, IOCSS in bit 6 and NOIOCSS in bit 7
	uint64_t cap_css = xnvme_bits_get(cap, XNVME_SPEC_BASE_REGISTERS_CAP_CSS);
	uint64_t iocss = (cap_css >> 6) & 0x1;
	uint64_t ncss = cap_css & 0x1;
	uint64_t noiocss = (cap_css >> 7) & 0x1;
	uint64_t css;

	if (iocss) {
		css = XNVME_TRANSPORT_CC_CSS_ALL_IO;
	} else if (ncss) {
		css = XNVME_TRANSPORT_CC_CSS_NVM;
	} else if (noiocss) {
		css = XNVME_TRANSPORT_CC_CSS_ADMIN_ONLY;
	} else {
		TRANSPORT_ERROR(
			"FAILED: unsupported IO command set configuration, cap.css: 0x%" PRIx64,
			noiocss | iocss | ncss);
		return -EINVAL;
	}
	*cc = (uint32_t)xnvme_bits_set(*cc, XNVME_SPEC_BASE_REGISTERS_CC_CSS, css);

	return 0;
}

int
xnvme_transport_fabric_enable(struct xnvme_transport_ctrlr *ctrlr,
			      struct xnvme_transport_qpair *admin_qpair, bool is_discovery,
			      uint16_t *mqes)
{
	uint64_t cap;
	uint32_t cc;
	uint32_t csts = 0;
	uint64_t timeout_ns;
	int err;

	// determine controller capabilities
	err = _transport_fabric_prop_get64(admin_qpair,
					   offsetof(struct xnvme_spec_base_registers, cap), &cap);
	if (err) {
		return err;
	}
	if (mqes) {
		*mqes = xnvme_bits_get(cap, XNVME_SPEC_BASE_REGISTERS_CAP_MQES);
	}

	err = _transport_fabric_prop_get32(admin_qpair,
					   offsetof(struct xnvme_spec_base_registers, cc), &cc);
	if (err) {
		return err;
	}

	TRANSPORT_DEBUG("INFO: Controller CAP:");
	xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY_FABRICS, &cap, sizeof(cap));

	TRANSPORT_DEBUG("INFO: Controller CC:");
	xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY_FABRICS, &cc, sizeof(cc));

	// calculate timeout
	timeout_ns = _transport_calculate_timeout(cap);

	// A controller that is already enabled must be left as is, as disabling it is not handled
	// here
	if (xnvme_bits_get(cc, XNVME_SPEC_BASE_REGISTERS_CC_EN)) {
		return 0;
	}

	// host configures controller settings
	if (is_discovery) {
		cc = 0; // Cleared for discovery controllers
	} else {
		err = _transport_calculate_css(cap, &cc);
		if (err) {
			return err;
		}

		// memory page size, default to 4KiB
		cc = (uint32_t)xnvme_bits_set(cc, XNVME_SPEC_BASE_REGISTERS_CC_MPS, 0b000);
		// round-robin
		cc = (uint32_t)xnvme_bits_set(cc, XNVME_SPEC_BASE_REGISTERS_CC_AMS, 0b000);

		// NVME specification allows different queue entry sizes, but
		// spdk only allows 64b for IO Submission Queue Entries
		// IO Submission Queue Entry Size, 64 bytes
		cc = (uint32_t)xnvme_bits_set(cc, XNVME_SPEC_BASE_REGISTERS_CC_IOSQES, 0b0110);
		// IO Completion Queue Entry Size, 16 bytes
		cc = (uint32_t)xnvme_bits_set(cc, XNVME_SPEC_BASE_REGISTERS_CC_IOCQES, 0b0100);
	}

	// enable controller
	cc = (uint32_t)xnvme_bits_set(cc, XNVME_SPEC_BASE_REGISTERS_CC_EN, 1);
	err = _transport_fabric_prop_set32(admin_qpair,
					   offsetof(struct xnvme_spec_base_registers, cc), cc);
	if (err) {
		return err;
	}

	err = _transport_fabric_wait_ready(admin_qpair, true, timeout_ns, &csts);
	if (err) {
		return err;
	}

	TRANSPORT_DEBUG("INFO: Controller CSTS:");
	xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY_FABRICS, &csts, sizeof(csts));

	TRANSPORT_DEBUG("INFO: Controller CSTS Ready: %" PRIu64,
			xnvme_bits_get(csts, XNVME_SPEC_BASE_REGISTERS_CSTS_RDY));

	if (is_discovery) {
		err = xnvme_transport_discovery_get_log(ctrlr, admin_qpair);
		if (err) {
			TRANSPORT_ERROR("FAILED: xnvme_transport_discovery_get_log(), err: %d",
					err);
			return err;
		}
		TRANSPORT_DEBUG("INFO: Successfully retrieved discovery log");
	}

	return 0;
}
