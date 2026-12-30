// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The public queries of libxnvme_cplane.h, answered by UPCIE_IPC_OP_STATUS of the server's
 * socket. The queries connect as an observer, so the server allots them no mappings.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include "nvme/nvme_ipc_msg.h"

/*
 * The status of the server at `path`, inside `*buf`, which the caller frees
 *
 * Returns -ENOENT when nobody serves `path`.
 */
static int
_status(const char *path, void **buf, struct upcie_ipc_status **status)
{
	struct upcie_ipc_conn conn = {.sock = -1};
	size_t status_nbytes = 0;
	int err;

	*buf = NULL;

	err = xnvme_be_upcie_ipc_client_conn_open(&conn, path, UPCIE_IPC_VERSION_FLAG_OBSERVER);
	if (err) {
		return ((err == -ENOENT) || (err == -ECONNREFUSED)) ? -ENOENT : err;
	}

	*buf = calloc(1, conn.msg_nbytes_max);
	if (!*buf) {
		upcie_ipc_conn_close(&conn);
		return -ENOMEM;
	}

	err = upcie_ipc_conn_status(&conn, *buf, conn.msg_nbytes_max, status, &status_nbytes);
	upcie_ipc_conn_close(&conn);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_ipc_conn_status(%s); err(%d)", path, err);
		free(*buf);
		*buf = NULL;
	}

	return err;
}

/* The NVMe domain's entry of the device `index`, zeroed when the status has none */
static void
_status_ctrlr(const struct upcie_ipc_status *status, uint32_t index,
	      struct nvme_ipc_status_ctrlr *ctrlr)
{
	const struct nvme_ipc_status *domain =
		(const void *)((const uint8_t *)status + status->nbytes);
	const uint8_t *entries = (const uint8_t *)(domain + 1);
	size_t nbytes;

	memset(ctrlr, 0, sizeof(*ctrlr));
	if ((status->domain_nbytes < sizeof(*domain)) || (index >= domain->nctrlrs) ||
	    (sizeof(*domain) + (size_t)domain->nctrlrs * domain->ctrlr_nbytes >
	     status->domain_nbytes)) {
		return;
	}

	nbytes = (domain->ctrlr_nbytes < sizeof(*ctrlr)) ? domain->ctrlr_nbytes : sizeof(*ctrlr);
	memcpy(ctrlr, entries + (size_t)index * domain->ctrlr_nbytes, nbytes);
}

int
xnvme_cplane_server_alive(uint32_t cplane_id)
{
	struct upcie_ipc_status *status;
	char path[256] = {0};
	void *buf;
	int err;

	xnvme_be_upcie_ipc_serve_path(cplane_id, path, sizeof(path));

	err = _status(path, &buf, &status);
	free(buf);
	if (err) {
		return (err == -ENOENT) ? 0 : err;
	}

	return 1;
}

int
xnvme_cplane_get_info(uint32_t cplane_id, struct xnvme_cplane_info *info)
{
	struct upcie_ipc_status *status;
	char path[256] = {0};
	void *buf;
	int err;

	if (!info) {
		return -EINVAL;
	}

	xnvme_be_upcie_ipc_serve_path(cplane_id, path, sizeof(path));

	err = _status(path, &buf, &status);
	if (err) {
		return err;
	}

	memset(info, 0, sizeof(*info));

	/* The status lists the observer asking among the clients */
	info->nconnections = status->nclients;
	info->nctrlrs_held = status->ndevs;

	for (uint32_t i = 0; (i < status->ndevs) && (info->nctrlrs < XNVME_CPLANE_MAX_CTRLRS);
	     ++i) {
		struct upcie_ipc_status_dev dev;

		upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_DEV, i, &dev,
					    sizeof(dev));
		snprintf(info->ctrlrs[info->nctrlrs], sizeof(info->ctrlrs[0]), "%.*s",
			 (int)sizeof(dev.bdf), dev.bdf);
		info->nctrlrs++;
	}

	free(buf);

	return 0;
}

/* The information of `uri` from the status of the server at `path`; -ENOENT when it has none */
static int
_ctrlr_info(const char *path, const char *uri, struct xnvme_cplane_ctrlr_info *info)
{
	struct upcie_ipc_status *status;
	void *buf;
	int err;

	err = _status(path, &buf, &status);
	if (err) {
		return err;
	}

	err = -ENOENT;
	for (uint32_t i = 0; i < status->ndevs; ++i) {
		struct nvme_ipc_status_ctrlr ctrlr;
		struct upcie_ipc_status_dev dev;

		upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_DEV, i, &dev,
					    sizeof(dev));
		if (strncmp(dev.bdf, uri, sizeof(dev.bdf))) {
			continue;
		}

		_status_ctrlr(status, i, &ctrlr);

		memset(info, 0, sizeof(*info));
		for (uint32_t c = 0; (i < 64) && (c < status->nclients); ++c) {
			struct upcie_ipc_status_client client;

			upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_CLIENT, c,
						    &client, sizeof(client));
			info->nconnections += (client.devs & (1ULL << i)) ? 1 : 0;
		}
		info->nsq_used = ctrlr.nqpairs;
		info->ncq_used = ctrlr.nqpairs;
		info->nsq_total = ctrlr.nsqa;
		info->ncq_total = ctrlr.ncqa;
		info->initialized =
			!(dev.flags & (UPCIE_IPC_DEV_FLAG_FAILED | UPCIE_IPC_DEV_FLAG_REMOVED));
		err = 0;
		break;
	}

	free(buf);

	return err;
}

int
xnvme_cplane_get_ctrlr_info(const char *uri, struct xnvme_cplane_ctrlr_info *info)
{
	struct dirent *entry;
	DIR *dir;

	if (!uri || !info) {
		return -EINVAL;
	}

	/* Nothing registers servers, so each server's socket in /tmp is asked in turn */
	dir = opendir("/tmp");
	if (!dir) {
		return -errno;
	}

	while ((entry = readdir(dir))) {
		char path[256] = {0};
		unsigned int cplane_id;
		int end = 0;

		if ((sscanf(entry->d_name, "xnvme-homi-%u-upcie.sock%n", &cplane_id, &end) != 1) ||
		    !end || entry->d_name[end]) {
			continue;
		}

		xnvme_be_upcie_ipc_serve_path(cplane_id, path, sizeof(path));
		if (!_ctrlr_info(path, uri, info)) {
			closedir(dir);
			return 0;
		}
	}

	closedir(dir);

	return -ENOENT;
}

#else
int
xnvme_cplane_server_alive(uint32_t XNVME_UNUSED(cplane_id))
{
	return -ENOSYS;
}

int
xnvme_cplane_get_info(uint32_t XNVME_UNUSED(cplane_id),
		      struct xnvme_cplane_info *XNVME_UNUSED(info))
{
	return -ENOSYS;
}

int
xnvme_cplane_get_ctrlr_info(const char *XNVME_UNUSED(uri),
			    struct xnvme_cplane_ctrlr_info *XNVME_UNUSED(info))
{
	return -ENOSYS;
}
#endif
