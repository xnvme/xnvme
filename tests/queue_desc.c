// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * Queue pairs created with xnvme_queue_desc_create() in memory the caller provides. The test
 * creates and deletes queue pairs and submits no I/O, so it leaves the namespace untouched.
 */
#include <errno.h>
#include <libxnvme.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEPTH 64

static int
expect(const char *what, int got, int want)
{
	if (got != want) {
		xnvme_cli_pinf("FAILED: %s returned %d, expected %d", what, got, want);
		return 1;
	}

	return 0;
}

static int
desc_check(const struct xnvme_queue_desc *desc, uint32_t depth)
{
	uint32_t stride = desc->cqdb - desc->sqdb;

	if (!desc->qid || (desc->depth != depth) || (desc->phase != 1) || desc->rsvd[0] ||
	    desc->rsvd[1] || desc->rsvd[2]) {
		xnvme_cli_pinf("FAILED: qid(%u) depth(%u) phase(%u) for a queue of depth(%u)",
			       desc->qid, desc->depth, desc->phase, depth);
		return 1;
	}
	if ((desc->cqdb <= desc->sqdb) || (stride & (stride - 1)) || (stride < 4) ||
	    (desc->sqdb != 2 * desc->qid * stride) || (desc->cqdb + 4 > 4096)) {
		xnvme_cli_pinf("FAILED: qid(%u) has doorbells at sqdb(0x%x) cqdb(0x%x)", desc->qid,
			       desc->sqdb, desc->cqdb);
		return 1;
	}

	return 0;
}

static int
test_create(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	struct xnvme_queue_desc first = {0}, second = {0}, again = {0};
	size_t align = 4096, host_nbytes, db_nbytes = 0;
	void *sq = NULL, *cq = NULL, *host = NULL;
	int err, fails = 0, fd;

	sq = xnvme_buf_alloc(dev, DEPTH * 64 * 2);
	cq = xnvme_buf_alloc(dev, 4096 * 2);
	if (!sq || !cq) {
		xnvme_cli_pinf("FAILED: xnvme_buf_alloc()");
		err = -ENOMEM;
		goto exit;
	}
	memset(cq, 0, 4096 * 2);

	fails += expect("a depth of 1", xnvme_queue_desc_create(dev, sq, cq, 1, &first), -ERANGE);
	fails += expect("a submission queue off a page boundary",
			xnvme_queue_desc_create(dev, (char *)sq + 64, cq, DEPTH, &first), -EINVAL);

	err = xnvme_buf_get_alignment(dev, &align);
	// xnvme_buf_register() takes whole units of the alignment, above 4096 on some backends
	host_nbytes = align > 4096 ? align : 4096;
	if (err || posix_memalign(&host, host_nbytes, host_nbytes)) {
		xnvme_cli_pinf("FAILED: memory for the unregistered case");
		err = err ? err : -ENOMEM;
		goto exit;
	}
	fails += expect("an unregistered completion queue",
			xnvme_queue_desc_create(dev, sq, host, DEPTH, &first), -EINVAL);

	err = xnvme_queue_desc_create(dev, sq, cq, DEPTH, &first);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create()", err);
		goto exit;
	}
	fails += desc_check(&first, DEPTH);

	err = xnvme_queue_desc_create(dev, (char *)sq + DEPTH * 64, (char *)cq + 4096, DEPTH,
				      &second);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create(), the second", err);
		goto exit;
	}
	fails += desc_check(&second, DEPTH);
	if (second.qid == first.qid) {
		xnvme_cli_pinf("FAILED: both queue pairs have qid(%u)", first.qid);
		fails += 1;
	}
	xnvme_cli_pinf("qid(%u) sqdb(0x%x) cqdb(0x%x); qid(%u) sqdb(0x%x) cqdb(0x%x)", first.qid,
		       first.sqdb, first.cqdb, second.qid, second.sqdb, second.cqdb);

	fd = xnvme_queue_desc_doorbells(dev, &db_nbytes);
	if (fd == -ENOTSUP) {
		xnvme_cli_pinf("INFO: the doorbells are not exported here, not checked");
	} else if (fd < 0) {
		xnvme_cli_perr("xnvme_queue_desc_doorbells()", fd);
		fails += 1;
	} else {
		off_t size = lseek(fd, 0, SEEK_END);

		if ((db_nbytes != 4096) || (size != (off_t)db_nbytes)) {
			xnvme_cli_pinf("FAILED: the doorbell dma-buf has %lld bytes, nbytes(%zu)",
				       (long long)size, db_nbytes);
			fails += 1;
		}
		close(fd);
	}

	fails += expect("deleting the first", xnvme_queue_desc_delete(dev, &first), 0);
	fails += expect("deleting the second", xnvme_queue_desc_delete(dev, &second), 0);

	err = xnvme_queue_desc_create(dev, sq, cq, DEPTH, &again);
	if (err) {
		xnvme_cli_perr("xnvme_queue_desc_create() after the deletes", err);
		goto exit;
	}
	if ((again.qid != first.qid) && (again.qid != second.qid)) {
		xnvme_cli_pinf("FAILED: qid(%u) after deleting qid(%u) and qid(%u)", again.qid,
			       first.qid, second.qid);
		fails += 1;
	}
	fails += expect("deleting it", xnvme_queue_desc_delete(dev, &again), 0);

	err = xnvme_buf_register(dev, host, host_nbytes);
	if ((err == -ENOSYS) || (err == -ENOTSUP)) {
		xnvme_cli_pinf("INFO: this memory is not registered here, not checked");
	} else if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		fails += 1;
	} else {
		memset(host, 0, host_nbytes);
		err = xnvme_queue_desc_create(dev, sq, host, DEPTH, &again);
		fails += expect("a registered completion queue", err, 0);
		if (!err) {
			fails += desc_check(&again, DEPTH);
			fails += expect("deleting it", xnvme_queue_desc_delete(dev, &again), 0);
		}
		fails += expect("xnvme_buf_unregister()", xnvme_buf_unregister(dev, host), 0);
	}

	err = fails ? -EIO : 0;

exit:
	free(host);
	xnvme_buf_free(dev, cq);
	xnvme_buf_free(dev, sq);

	return err;
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"create",
		"Create and delete queue pairs in memory the caller provides",
		"Create and delete queue pairs in memory the caller provides, check the "
		"descriptors, the doorbell dma-buf and the errors for memory that does not fit",
		test_create,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_SYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test queue pairs created in memory the caller provides",
	.descr_short = "Test queue pairs created in memory the caller provides",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
