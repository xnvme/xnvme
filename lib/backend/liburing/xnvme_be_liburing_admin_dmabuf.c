// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <xnvme_be.h>

#ifdef XNVME_BE_LIBURING_DMABUF_ENABLED
#include <errno.h>
#include <xnvme_dev.h>
#include <xnvme_be_linux.h>
#include <xnvme_be_liburing.h>
#include <xnvme_be_liburing_dmabuf.h>

// The NVMe ioctls take the payload by address, so a payload in a registered dma-buf would reach
// the memory mapped at that address instead of the dma-buf

static int
cmd_admin(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
	  size_t mbuf_nbytes)
{
	int err;

	err = xnvme_be_liburing_dmabuf_untranslated_dev(ctx->dev, dbuf, dbuf_nbytes);
	err = err ? err : xnvme_be_liburing_dmabuf_untranslated_dev(ctx->dev, mbuf, mbuf_nbytes);

	return err ? err
		   : g_xnvme_be_linux_admin_nvme.cmd_admin(ctx, dbuf, dbuf_nbytes, mbuf,
							   mbuf_nbytes);
}

static int
cmd_pseudo(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
	   size_t mbuf_nbytes)
{
	return g_xnvme_be_linux_admin_nvme.cmd_pseudo(ctx, dbuf, dbuf_nbytes, mbuf, mbuf_nbytes);
}

struct xnvme_be_admin g_xnvme_be_liburing_admin_dmabuf = {
	.id = "nvme",
	.cmd_admin = cmd_admin,
	.cmd_pseudo = cmd_pseudo,
};
#endif
