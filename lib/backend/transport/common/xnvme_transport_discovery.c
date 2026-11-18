// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <inttypes.h>
#include <string.h>

#include <xnvme_transport_base.h>
#include <xnvme_transport_debug.h>
#include <xnvme_transport_ctrlr.h>
#include <xnvme_transport_fabric.h>
#include <xnvme_transport_subsys.h>

// The log buffer holds the header and this many entries
#define TRANSPORT_DISCOVERY_MAX_ENTRIES 3

#define TRANSPORT_DEBUG_CATEGORY TRANSPORT_DEBUG_CATEGORY_DISCOVERY

static inline void
_transport_discovery_walk_log(struct xnvme_transport_ctrlr *ctrlr, void *buf)
{
	struct xnvme_spec_base_log_discovery *log_page = buf;
	struct xnvme_spec_base_discovery_log_page_entry *entry;
	struct xnvme_transport_subsys *subsys;
	uint64_t nentries;
	uint64_t i;
	int err;

	if (!log_page) {
		TRANSPORT_ERROR("FAILED: discovery log page is NULL");
		return;
	}

	TRANSPORT_DEBUG("INFO: Discovery Log Page:");
	xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY, log_page, sizeof(*log_page));

	TRANSPORT_DEBUG("INFO: Discovery Log Page Header: genctr=%" PRIu64
			", recfmt=%u, numrec=%" PRIu64 ", tdlpl=%u",
			log_page->genctr, log_page->recfmt, log_page->numrec, log_page->tdlpl);

	// NUMREC counts every record on the controller, only the requested ones were transferred
	nentries = log_page->numrec;
	if (nentries > TRANSPORT_DISCOVERY_MAX_ENTRIES) {
		TRANSPORT_ERROR("FAILED: discovery log has %" PRIu64 " entries, only %d retrieved",
				nentries, TRANSPORT_DISCOVERY_MAX_ENTRIES);
		nentries = TRANSPORT_DISCOVERY_MAX_ENTRIES;
	}

	for (i = 0; i < nentries; ++i) {
		// The entries follow the header of the log page
		entry = (struct xnvme_spec_base_discovery_log_page_entry *)((char *)buf +
									    sizeof(*log_page) +
									    i * sizeof(*entry));
		TRANSPORT_DEBUG("INFO: Discovery Log Entry %" PRIu64 ":", i);
		xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY, entry, sizeof(*entry));

		TRANSPORT_DEBUG("INFO: Discovery Log Entry %" PRIu64
				" Details: cntlid=%u, asqsz=%u, portid=%u",
				i, entry->cntlid, entry->asqsz, entry->portid);

		// The target controls these bytes, so require a terminator before using them as a
		// string
		if (!memchr(entry->subnqn, '\0', sizeof(entry->subnqn))) {
			TRANSPORT_ERROR("FAILED: Discovery Log Entry %" PRIu64
					" has an unterminated subnqn",
					i);
			continue;
		}
		TRANSPORT_DEBUG("INFO: Discovery Log Entry %" PRIu64 " Details: subnqn=%s", i,
				entry->subnqn);

		subsys = xnvme_transport_ctrlr_find_first_subsys(ctrlr,
								 (const char *)entry->subnqn);
		if (subsys) {
			TRANSPORT_DEBUG("INFO: Found subsys for subnqn=%s", entry->subnqn);
		} else {
			TRANSPORT_DEBUG("INFO: No subsys found for subnqn=%s", entry->subnqn);

			err = xnvme_transport_subsys_create(ctrlr, (const char *)entry->subnqn,
							    &subsys);
			if (err) {
				TRANSPORT_ERROR("FAILED: xnvme_transport_subsys_create(), err: %d",
						err);
			}
		}
	}
}

int
xnvme_transport_discovery_get_log(struct xnvme_transport_ctrlr *ctrlr,
				  struct xnvme_transport_qpair *admin_qpair)
{
	struct xnvme_cmd_prep_adm_get_log_page_args args = {
		.lid = XNVME_SPEC_BASE_LOG_PAGE_DISCOVERY,
	};
	struct xnvme_cmd_ctx ctx = {0};
	void *buf;
	void *handle;
	int err;
	uint64_t size;
	uint32_t key;

	size = sizeof(struct xnvme_spec_base_log_discovery) +
	       TRANSPORT_DISCOVERY_MAX_ENTRIES *
		       sizeof(struct xnvme_spec_base_discovery_log_page_entry);
	buf = calloc(1, size);
	if (!buf) {
		TRANSPORT_ERROR("FAILED: allocate buffer for discovery log");
		return -ENOMEM;
	}

	err = xnvme_transport_ctrlr_reg(ctrlr, buf, size, &handle, &key);
	if (err) {
		TRANSPORT_ERROR("FAILED: xnvme_transport_ctrlr_reg(), err: %d", err);
		goto free_log_buffer;
	}

	// NUMD is 0's based; NSID, CSI and the Log Page Offset stay zero
	args.numd = (uint32_t)(size >> 2) - 1;
	TRANSPORT_DEBUG("INFO: size=%" PRIu64 ", numd: %u", size, args.numd);

	xnvme_dev_get_cmd_ctx(admin_qpair->dev, &ctx);
	err = xnvme_cmd_prep_adm_get_log_page(&ctx.cmd, &args);
	if (err) {
		TRANSPORT_ERROR("FAILED: xnvme_cmd_prep_adm_get_log_page(), err: %d", err);
		goto deregister_log_buffer_mr;
	}
	xnvme_transport_sqe_set_keyed_sgl(&ctx.cmd, buf, size, key);

	err = xnvme_transport_qpair_submit_sync(admin_qpair, &ctx);
	if (err) {
		TRANSPORT_ERROR("FAILED: xnvme_transport_qpair_submit_sync(), err: %d", err);
		goto deregister_log_buffer_mr;
	}

	if (xnvme_cmd_ctx_cpl_status(&ctx)) {
		TRANSPORT_ERROR("FAILED: discovery log command completion status indicates error");
		err = -ECONNREFUSED;
		goto deregister_log_buffer_mr;
	}

	_transport_discovery_walk_log(ctrlr, buf);

deregister_log_buffer_mr:
	xnvme_transport_ctrlr_dereg(ctrlr, handle);
free_log_buffer:
	free(buf);

	return err;
}
