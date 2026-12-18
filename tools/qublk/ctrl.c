// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ctrl.h"
#include "zoned.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <liburing.h>

#define CTRL_DEV "/dev/ublk-control"

// ADD_DEV of an identifier serve has just deleted; see qublk_ctrl_add_dev()
#define CTRL_ADD_RETRY_US 20000
#define CTRL_ADD_RETRY_MS 3000

// Returns an io_uring failure, printed; the command's own result is in '*res'
static int
ctrl_uring_cmd_res(int ctrl_fd, uint32_t cmd_op, const struct ublksrv_ctrl_cmd *cmd, int *res)
{
	struct io_uring ring;
	struct io_uring_params p = {
		.flags = IORING_SETUP_SQE128 | IORING_SETUP_CQE32,
	};
	struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;
	int rc;

	rc = io_uring_queue_init_params(2, &ring, &p);
	if (rc < 0) {
		fprintf(stderr, "io_uring_queue_init_params(ctrl): %s\n", strerror(-rc));
		return rc;
	}

	sqe = io_uring_get_sqe(&ring);
	if (!sqe) {
		io_uring_queue_exit(&ring);
		return -ENOMEM;
	}

	io_uring_prep_rw(IORING_OP_URING_CMD, sqe, ctrl_fd, NULL, 0, 0);
	sqe->cmd_op = cmd_op;
	memset(sqe->cmd, 0, 80);
	memcpy(sqe->cmd, cmd, sizeof(*cmd));

	rc = io_uring_submit_and_wait(&ring, 1);
	if (rc < 0) {
		fprintf(stderr, "io_uring_submit_and_wait(ctrl 0x%x): %s\n", cmd_op,
			strerror(-rc));
		io_uring_queue_exit(&ring);
		return rc;
	}

	rc = io_uring_peek_cqe(&ring, &cqe);
	if (rc < 0) {
		fprintf(stderr, "io_uring_peek_cqe(ctrl 0x%x): %s\n", cmd_op, strerror(-rc));
		io_uring_queue_exit(&ring);
		return rc;
	}

	*res = cqe->res;
	io_uring_cqe_seen(&ring, cqe);
	io_uring_queue_exit(&ring);

	return 0;
}

static int
ctrl_uring_cmd(int ctrl_fd, uint32_t cmd_op, const struct ublksrv_ctrl_cmd *cmd)
{
	int rc, res;

	rc = ctrl_uring_cmd_res(ctrl_fd, cmd_op, cmd, &res);
	if (rc < 0) {
		return rc;
	}

	if (res < 0) {
		fprintf(stderr, "ublk ctrl cmd 0x%x failed: %s\n", cmd_op, strerror(-res));
		return res;
	}

	return 0;
}

// For the commands whose failures the caller expects and reports itself
static int
ctrl_uring_cmd_quiet(int ctrl_fd, uint32_t cmd_op, const struct ublksrv_ctrl_cmd *cmd)
{
	int rc, res;

	rc = ctrl_uring_cmd_res(ctrl_fd, cmd_op, cmd, &res);

	return rc < 0 ? rc : res;
}

int
qublk_ctrl_open(struct qublk_dev *dev)
{
	dev->ctrl_fd = open(CTRL_DEV, O_RDWR | O_CLOEXEC);
	if (dev->ctrl_fd < 0) {
		fprintf(stderr, "open(%s): %s\n", CTRL_DEV, strerror(errno));
		return -errno;
	}

	return 0;
}

void
qublk_ctrl_close(struct qublk_dev *dev)
{
	if (dev->ctrl_fd >= 0) {
		close(dev->ctrl_fd);
		dev->ctrl_fd = -1;
	}
}

int
qublk_ctrl_get_features(struct qublk_dev *dev, uint64_t *features)
{
	uint64_t buf[UBLK_FEATURES_LEN / sizeof(uint64_t)] = {0};
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)-1,
		.queue_id = (uint16_t)-1,
		.addr = (uint64_t)(uintptr_t)buf,
		.len = sizeof(buf),
	};
	int rc;

	rc = ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_GET_FEATURES, &cmd);
	if (rc < 0) {
		return rc;
	}

	*features = buf[0];
	return 0;
}

int
qublk_ctrl_add_dev(struct qublk_dev *dev)
{
	struct ublksrv_ctrl_dev_info info = {
		.nr_hw_queues = dev->nqueues,
		.queue_depth = dev->qdepth,
		.max_io_buf_bytes = dev->max_io_buf,
		.dev_id = (uint32_t)dev->dev_id,
		.flags = dev->flags,
	};
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
		.addr = (uint64_t)(uintptr_t)&info,
		.len = sizeof(info),
	};
	struct timespec t0, t;
	int rc, res;

	if (!dev->add_retry) {
		rc = ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_ADD_DEV, &cmd);
		if (rc < 0) {
			return rc;
		}

		dev->dev_id = (int)info.dev_id;
		return 0;
	}

	// GET_DEV_INFO reports a deleted device gone once its last reference is
	// dropped, but the kernel frees the identifier a little later, after the
	// queues; until then ADD_DEV of it fails with EEXIST. Only ADD_DEV shows
	// when that has happened, so retry it quietly for a bounded time.
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		rc = ctrl_uring_cmd_res(dev->ctrl_fd, UBLK_U_CMD_ADD_DEV, &cmd, &res);
		if (rc < 0) {
			return rc;
		}
		rc = res;
		if (rc != -EEXIST) {
			break;
		}
		clock_gettime(CLOCK_MONOTONIC, &t);
		if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 >=
		    CTRL_ADD_RETRY_MS) {
			break;
		}
		usleep(CTRL_ADD_RETRY_US);
	}
	if (rc < 0) {
		fprintf(stderr, "ublk ctrl cmd 0x%x failed: %s\n",
			(unsigned int)UBLK_U_CMD_ADD_DEV, strerror(-rc));
		return rc;
	}

	dev->dev_id = (int)info.dev_id;
	return 0;
}

int
qublk_ctrl_set_params(struct qublk_dev *dev)
{
	const struct xnvme_geo *geo = dev->geo;
	uint8_t lba_shift = dev->lba_shift;
	uint64_t dev_sectors_512 = geo->tbytes >> XNVME_UNIVERSAL_SECT_SH;
	struct ublk_params params = {
		.len = sizeof(params),
		.types = UBLK_PARAM_TYPE_BASIC,
		.basic =
			{
				.attrs = (dev->has_vwc ? UBLK_ATTR_VOLATILE_CACHE : 0) |
					 ((dev->has_vwc && dev->has_fua) ? UBLK_ATTR_FUA : 0),
				.logical_bs_shift = lba_shift,
				.physical_bs_shift = dev->physical_bs_shift,
				.io_opt_shift = dev->io_opt_shift,
				.io_min_shift = dev->io_min_shift,
				.chunk_sectors = dev->chunk_sectors,
				.max_sectors = dev->max_io_buf >> XNVME_UNIVERSAL_SECT_SH,
				.dev_sectors = dev_sectors_512,
			},
	};
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
		.addr = (uint64_t)(uintptr_t)&params,
		.len = sizeof(params),
	};

	// Sent when either op is served; a zero limit keeps that op away. The
	// kernel requires a granularity, and one segment for a discard limit
	if (dev->has_dsm || dev->has_write_zeroes) {
		params.types |= UBLK_PARAM_TYPE_DISCARD;
		params.discard.discard_granularity = 1u << lba_shift;
		params.discard.max_discard_sectors = dev->max_discard_sectors;
		params.discard.max_discard_segments = 1;
		params.discard.max_write_zeroes_sectors = dev->max_write_zeroes_sectors;
	}

	qublk_zoned_set_params(dev, &params);

	return ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_SET_PARAMS, &cmd);
}

int
qublk_ctrl_start_dev(struct qublk_dev *dev)
{
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
		.data[0] = (uint64_t)getpid(),
	};
	return ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_START_DEV, &cmd);
}

int
qublk_ctrl_stop_dev(struct qublk_dev *dev)
{
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
	};
	return ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_STOP_DEV, &cmd);
}

int
qublk_ctrl_del_dev(struct qublk_dev *dev)
{
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
	};
	return ctrl_uring_cmd(dev->ctrl_fd, UBLK_U_CMD_DEL_DEV, &cmd);
}

int
qublk_ctrl_get_dev_info(struct qublk_dev *dev, struct ublksrv_ctrl_dev_info *info)
{
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
		.addr = (uint64_t)(uintptr_t)info,
		.len = sizeof(*info),
	};

	return ctrl_uring_cmd_quiet(dev->ctrl_fd, UBLK_U_CMD_GET_DEV_INFO, &cmd);
}

int
qublk_ctrl_del_dev_async(struct qublk_dev *dev)
{
	struct ublksrv_ctrl_cmd cmd = {
		.dev_id = (uint32_t)dev->dev_id,
		.queue_id = (uint16_t)-1,
	};

	return ctrl_uring_cmd_quiet(dev->ctrl_fd, UBLK_U_CMD_DEL_DEV_ASYNC, &cmd);
}
