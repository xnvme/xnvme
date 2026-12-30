// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/nvme_ioctl.h>

#include <libxnvme.h>

// NVME_IOCTL_ADMIN64_CMD straight on a CUSE mimic: xNVMe's own command path only ever
// issues the 32-bit NVME_IOCTL_ADMIN_CMD
static int
sub_identify64(struct xnvme_cli *cli)
{
	struct nvme_passthru_cmd64 cmd = {0};
	unsigned char data[4096] = {0};
	unsigned char first[4096] = {0};
	uint16_t vid = 0;
	int fd, err = 0;

	fd = open(cli->args.uri, O_RDWR);
	if (fd < 0) {
		err = -errno;
		xnvme_cli_perr("open()", err);
		return err;
	}

	// With --count, the ioctl is issued that many times on one open
	for (uint64_t i = 0; i < (cli->args.count ? cli->args.count : 1); ++i) {
		memset(&cmd, 0, sizeof(cmd));
		memset(data, 0, sizeof(data));
		cmd.opcode = 0x06; // Identify
		cmd.cdw10 = 1;     // CNS: Identify Controller
		cmd.addr = (uint64_t)(uintptr_t)data;
		cmd.data_len = sizeof(data);

		err = ioctl(fd, NVME_IOCTL_ADMIN64_CMD, &cmd);
		if (err < 0) {
			err = -errno;
			xnvme_cli_perr("ioctl(NVME_IOCTL_ADMIN64_CMD)", err);
			break;
		}
		if (err != 0) {
			xnvme_cli_pinf("FAILED: NVMe status(0x%x)", err);
			err = -EIO;
			break;
		}

		if (!i) {
			memcpy(first, data, sizeof(first));
		} else if (memcmp(data, first, sizeof(first))) {
			xnvme_cli_pinf("FAILED: ioctl %" PRIu64 " read other data than the first",
				       i);
			err = -EIO;
			break;
		}
		memcpy(&vid, data, sizeof(vid));
	}
	close(fd);
	if (err) {
		return err;
	}

	xnvme_cli_pinf("LGTM: Identify Controller via NVME_IOCTL_ADMIN64_CMD, VID(0x%04x)", vid);

	return 0;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"identify64",
		"Issue an Identify Controller via the raw NVME_IOCTL_ADMIN64_CMD",
		"Issue an Identify Controller via the raw NVME_IOCTL_ADMIN64_CMD",
		sub_identify64,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Exercise NVME_IOCTL_ADMIN64_CMD directly",
	.descr_short = "Exercise NVME_IOCTL_ADMIN64_CMD directly",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
