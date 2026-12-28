// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libxnvme.h>
#include <xnvme_util.h>
#include <xnvme_vcs.h>

#include "ctrl.h"
#include "io.h"
#include "qublk.h"
#include "zoned.h"

#define QUBLK_DEFAULT_QDEPTH 64
#define QUBLK_DEFAULT_NQUEUES 1
#define QUBLK_DEFAULT_DEV_ID (-1) ///< Let the kernel assign the ublk device identifier
#define QUBLK_DEFAULT_MAX_IO_CAP (1u << 20)
#define QUBLK_NSLIST_LEN 1024 ///< Entries of one Identify active namespace list

static void
sigusr1_noop(int XNVME_UNUSED(sig))
{
}

static int
id_in(const char *id, const char **set, size_t n)
{
	for (size_t i = 0; id && i < n; i++) {
		if (!strcmp(id, set[i])) {
			return 1;
		}
	}

	return 0;
}

/*
 * Whether the resolved backend carries NVMe commands verbatim to the device:
 * the passthru async backends do, and emu/thrpool delegate each command to the
 * sync layer, so there it depends on the sync implementation being a passthru
 * -- psync and block translate the command into a plain pread()/pwrite().
 */
static uint8_t
backend_passes_nvme(const struct xnvme_dev *xdev)
{
	static const char *async_passthru[] = {
		"io_uring_cmd",
		"spdk",
		"libvfn",
		"upcie",
	};
	static const char *sync_passthru[] = {
		"nvme",
		"spdk",
		"libvfn",
		"upcie",
	};
	const struct xnvme_opts *opts = xnvme_dev_get_opts(xdev);

	if (id_in(opts->async, async_passthru, sizeof(async_passthru) / sizeof(*async_passthru))) {
		return 1;
	}

	if (!strcmp(opts->async, "emu") || !strcmp(opts->async, "thrpool")) {
		return (uint8_t)id_in(opts->sync, sync_passthru,
				      sizeof(sync_passthru) / sizeof(*sync_passthru));
	}

	return 0;
}

/*
 * Whether the resolved backend delivers the NVMe 'fua' bit to the device:
 * io_uring and libaio map it to RWF_DSYNC, and a passthru backend carries it
 * with the rest of the command; the other block-device paths drop it.
 */
static uint8_t
backend_honours_fua(const struct xnvme_dev *xdev)
{
	static const char *async_dsync[] = {
		"io_uring",
		"libaio",
	};
	const struct xnvme_opts *opts = xnvme_dev_get_opts(xdev);

	if (id_in(opts->async, async_dsync, sizeof(async_dsync) / sizeof(*async_dsync))) {
		return 1;
	}

	return backend_passes_nvme(xdev);
}

// Names the namespace types qublk cannot serve: a key-value namespace has no
// block-device model to map to
static const char *
geo_type_rejection(enum xnvme_geo_type type)
{
	switch (type) {
	case XNVME_GEO_KV:
		return "namespace is key-value";
	case XNVME_GEO_SLM:
		return "namespace is subsystem local memory";
	case XNVME_GEO_CP:
		return "namespace is computational programs";
	default:
		return "no namespace geometry";
	}
}

/*
 * DISCARD is served as Dataset Management deallocate when the backend passes
 * NVMe commands through, ONCS lists it, and the namespace is not zoned. The
 * limit follows the kernel's nvme_config_discard(): DMRSL when it fits 32-bit
 * sectors, else UINT32_MAX sectors rounded down to whole blocks.
 */
static void
dev_init_discard(struct qublk_dev *dev, const struct xnvme_spec_base_identify_controller *ctrlr,
		 uint8_t passes_nvme)
{
	const struct xnvme_spec_nvm_io_command_set_specific_identify_controller *nvm =
		(const struct xnvme_spec_nvm_io_command_set_specific_identify_controller *)
			xnvme_dev_get_ctrlr_css(dev->xdev);
	uint8_t sect_shift = dev->lba_shift - XNVME_UNIVERSAL_SECT_SH;
	uint64_t max_lbas = UINT32_MAX >> sect_shift;

	dev->has_dsm =
		passes_nvme && ctrlr && dev->geo->type != XNVME_GEO_ZONED &&
		xnvme_bits_get(ctrlr->oncs, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMDSMSV);
	if (!dev->has_dsm) {
		return;
	}

	// Zero when not reported, or when the NVM identify was not answered
	if (nvm->dmrsl && ((uint64_t)nvm->dmrsl << sect_shift) <= UINT32_MAX) {
		max_lbas = nvm->dmrsl;
	}

	dev->max_discard_sectors = (uint32_t)(max_lbas << sect_shift);
}

/*
 * WRITE_ZEROES is gated as DISCARD. The limit follows the kernel's
 * nvme_init_non_mdts_limits(): the MDTS transfer cap, or WZSL when reported,
 * and at most the 16-bit block count. WZSL is counted in 4 KiB pages, since
 * xNVMe does not expose CAP.MPSMIN; a larger page only allows more.
 */
static void
dev_init_write_zeroes(struct qublk_dev *dev,
		      const struct xnvme_spec_base_identify_controller *ctrlr, uint8_t passes_nvme,
		      uint32_t cap_max)
{
	const struct xnvme_spec_nvm_io_command_set_specific_identify_controller *nvm =
		(const struct xnvme_spec_nvm_io_command_set_specific_identify_controller *)
			xnvme_dev_get_ctrlr_css(dev->xdev);
	const struct xnvme_spec_nvm_identify_namespace *ns = xnvme_dev_get_ns(dev->xdev);
	uint8_t sect_shift = dev->lba_shift - XNVME_UNIVERSAL_SECT_SH;
	uint64_t max_lbas = cap_max >> dev->lba_shift;

	dev->has_write_zeroes =
		passes_nvme && ctrlr && dev->geo->type != XNVME_GEO_ZONED &&
		xnvme_bits_get(ctrlr->oncs, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_ONCS_NVMWZSV);
	if (!dev->has_write_zeroes) {
		return;
	}

	// 4 KiB << 20 already exceeds the 16-bit block count at any LBA size
	if (nvm->wzsl >= 20) {
		max_lbas = QUBLK_WRITE_ZEROES_MAX_LBAS;
	} else if (nvm->wzsl) {
		max_lbas = (4096ull << nvm->wzsl) >> dev->lba_shift;
	}
	max_lbas = XNVME_MIN_U64(max_lbas, QUBLK_WRITE_ZEROES_MAX_LBAS);
	dev->max_write_zeroes_sectors = (uint32_t)(max_lbas << sect_shift);

	// The kernel's NVME_NS_DEAC: deallocated blocks read as zeroes, and
	// Write Zeroes may deallocate
	dev->wz_deac =
		xnvme_bits_get(ns->dlfeat, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_DLFEAT_DRB) == 1 &&
		xnvme_bits_get(ns->dlfeat, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_DLFEAT_WZDS);
}

// Largest power of two not above 'val', as a shift; the kernel shifts a 32-bit 1
static uint8_t
pow2_floor_shift(uint64_t val)
{
	return (uint8_t)XNVME_MIN_U64(63 - __builtin_clzll(val), 31);
}

/*
 * Queue limits follow the kernel's nvme_update_disk_info() and
 * nvme_set_chunk_sectors(). ublk takes the sizes as shifts, so each is rounded
 * down to a power of two.
 *
 * ublk has no way to send "no io_opt"; it sets io_opt to 1 << io_opt_shift,
 * and only kernels from 6.13 round an io_opt of 1 down to none. Without an
 * optimal size, io_opt is sent as the physical block size, where the kernel
 * nvme driver reports 0.
 *
 * Without passthru or identify, every size is the LBA size and there is no
 * chunk.
 */
static void
dev_init_limits(struct qublk_dev *dev, const struct xnvme_spec_base_identify_controller *ctrlr,
		uint8_t passes_nvme)
{
	const struct xnvme_spec_nvm_identify_namespace *ns = xnvme_dev_get_ns(dev->xdev);
	uint64_t bs = 1ull << dev->lba_shift;
	uint64_t atomic_bs = bs, phys_bs = bs, io_opt = 0;
	uint32_t iob;

	dev->physical_bs_shift = dev->lba_shift;
	dev->io_min_shift = dev->lba_shift;
	dev->io_opt_shift = dev->lba_shift;
	dev->chunk_sectors = 0;
	if (!passes_nvme || !ctrlr || !ns) {
		return;
	}

	// A non-zero NABO is not supported by the kernel, which falls back to bs
	if (!ns->nabo) {
		if (xnvme_bits_get(ns->nsfeat, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_NSFEAT_NSABP) &&
		    ns->nawupf) {
			atomic_bs = (1ull + ns->nawupf) * bs;
		} else {
			atomic_bs = (1ull + ctrlr->awupf) * bs;
		}
	}
	// The kernel reads only bit 4 of OPTPERF, as NVME_NS_FEAT_IO_OPT
	if (xnvme_bits_get(ns->nsfeat, XNVME_SPEC_NVM_IDENTIFY_NAMESPACE_NSFEAT_OPTPERF) & 0x1) {
		phys_bs = (1ull + ns->npwg) * bs;
		if (ns->nows) {
			io_opt = (1ull + ns->nows) * bs;
		}
	}

	dev->physical_bs_shift = pow2_floor_shift(XNVME_MIN_U64(phys_bs, atomic_bs));
	dev->io_min_shift = pow2_floor_shift(phys_bs);
	dev->io_opt_shift = io_opt ? pow2_floor_shift(io_opt) : dev->physical_bs_shift;

	// Zoned namespaces take the zone size as the chunk instead
	iob = (uint32_t)ns->noiob << (dev->lba_shift - XNVME_UNIVERSAL_SECT_SH);
	if (xnvme_is_pow2(iob) && dev->geo->type != XNVME_GEO_ZONED) {
		dev->chunk_sectors = iob;
	}
}

/*
 * The backends of GPU runtimes allocate their buffers in GPU memory, and ublk_drv copies the
 * data of each request with the CPU between the block layer and the server's buffers
 */
static int
be_check(const char *uri, const char *be)
{
	static const char *gpu[] = {"cuda", "hip", "opencl"};

	for (size_t i = 0; be && (i < sizeof(gpu) / sizeof(*gpu)); ++i) {
		if (strstr(be, gpu[i])) {
			fprintf(stderr,
				"Failed: %s: the backend '%s' allocates GPU memory; qublk serves "
				"from host memory, use --be upcie\n",
				uri, be);
			return -EINVAL;
		}
	}

	return 0;
}

static int
dev_init_be_check(struct qublk_dev *dev)
{
	return be_check(dev->uri, xnvme_dev_get_opts(dev->xdev)->be);
}

static int
dev_init(struct qublk_dev *dev, uint32_t want_max_io)
{
	const struct xnvme_spec_base_identify_controller *ctrlr;
	uint8_t passes_nvme;
	uint32_t cap_max;
	int err;

	err = dev_init_be_check(dev);
	if (err) {
		return err;
	}

	dev->geo = xnvme_dev_get_geo(dev->xdev);
	// Before the LBA check: a key-value geometry has no LBA size, and
	// failing on that would hide the actual reason
	if (dev->geo->type != XNVME_GEO_CONVENTIONAL && dev->geo->type != XNVME_GEO_ZONED) {
		fprintf(stderr,
			"Failed: %s: %s; qublk serves only conventional and zoned NVMe "
			"namespaces\n",
			dev->uri, geo_type_rejection(dev->geo->type));
		return -EINVAL;
	}
	dev->lba_shift = (uint8_t)dev->geo->ssw;
	if (!xnvme_is_pow2(dev->geo->lba_nbytes) || dev->lba_shift < XNVME_UNIVERSAL_SECT_SH) {
		fprintf(stderr, "Failed: %s: unsupported LBA size\n", dev->uri);
		return -EINVAL;
	}

	ctrlr = xnvme_dev_get_ctrlr(dev->xdev);
	passes_nvme = backend_passes_nvme(dev->xdev);
	dev->has_vwc = ctrlr ? (uint8_t)xnvme_bits_get(
				       ctrlr->vwc, XNVME_SPEC_BASE_IDENTIFY_CONTROLLER_VWC_VWCP)
			     : 1;
	dev->has_fua = backend_honours_fua(dev->xdev);
	dev_init_discard(dev, ctrlr, passes_nvme);
	dev_init_limits(dev, ctrlr, passes_nvme);

	cap_max = dev->geo->mdts_nbytes ? dev->geo->mdts_nbytes : QUBLK_DEFAULT_MAX_IO_CAP;
	dev_init_write_zeroes(dev, ctrlr, passes_nvme, cap_max);
	dev->max_io_buf = (uint32_t)XNVME_MIN_U64(
		want_max_io ? want_max_io : QUBLK_DEFAULT_MAX_IO_CAP, cap_max);
	dev->max_io_buf &= ~(uint32_t)(sysconf(_SC_PAGESIZE) - 1);

	// After max_io_buf: the append limit and the report buffer depend on it
	if (dev->geo->type == XNVME_GEO_ZONED) {
		return qublk_zoned_init(dev, passes_nvme);
	}

	return 0;
}

static int
dev_add(struct qublk_dev *dev, const char *be)
{
	uint64_t feat = 0;
	int rc;

	rc = qublk_ctrl_open(dev);
	if (rc < 0) {
		return rc;
	}

	rc = qublk_ctrl_get_features(dev, &feat);
	if (rc < 0) {
		return rc;
	}

	if (!(feat & UBLK_F_CMD_IOCTL_ENCODE)) {
		xnvme_cli_perr("Failed: kernel lacks UBLK_F_CMD_IOCTL_ENCODE", -ENOSYS);
		return -ENOSYS;
	}

	rc = qublk_zoned_check_features(dev, feat);
	if (rc < 0) {
		return rc;
	}

	if (dev->user_copy && !(feat & UBLK_F_USER_COPY)) {
		xnvme_cli_perr("Failed: --user-copy: kernel lacks UBLK_F_USER_COPY (6.5+)",
			       -ENOSYS);
		return -ENOSYS;
	}

	rc = qublk_ctrl_add_dev(dev);
	if (rc < 0) {
		qublk_zoned_add_failed(dev, rc);
		return rc;
	}

	dev->added = 1;
	fprintf(stderr,
		"qublk: added ublk dev id=%d nqueues=%u qdepth=%u max_io=%u discard=%u "
		"write_zeroes=%u backend=%s uri=%s\n",
		dev->dev_id, dev->nqueues, dev->qdepth, dev->max_io_buf, dev->max_discard_sectors,
		dev->max_write_zeroes_sectors, be ? be : "(auto)", dev->uri);
	qublk_zoned_print_info(dev);

	rc = qublk_ctrl_set_params(dev);
	if (rc < 0) {
		return rc;
	}

	return qublk_io_init(dev);
}

static void
dev_add_cuse(struct qublk_dev *dev)
{
	char name[32];
	int rc;

	snprintf(name, sizeof(name), "ublkb%d-nvme", dev->dev_id);

	rc = xnvme_cuse_start(&dev->cuse_session, dev->xdev, name);
	if (rc && rc != -ENOSYS && rc != -ENOTSUP) {
		xnvme_cli_perr("Failed: xnvme_cuse_start(); skipped", rc);
	}
	dev->cuse = !rc;
}

static void
devs_teardown(struct qublk_dev *devs, uint32_t ndevs, struct qublk_thread *threads,
	      uint32_t nthreads)
{
	for (uint32_t d = 0; d < ndevs; d++) {
		// STOP_DEV first, as ubdsrv does: del_gendisk() waits on requests in
		// flight, so the queue threads must still be servicing; the kernel then
		// aborts the pending FETCHes, which is what makes the threads exit
		if (devs[d].started) {
			qublk_ctrl_stop_dev(&devs[d]);
		}

		devs[d].stop = 1;
	}

	qublk_io_threads_join(threads, nthreads);

	// Every session stopped before any device's qublk_io_fini() runs, for the
	// same reason they start only after every qublk_io_init()
	for (uint32_t d = 0; d < ndevs; d++) {
		xnvme_cuse_stop(&devs[d].cuse_session);
	}

	for (uint32_t d = 0; d < ndevs; d++) {
		qublk_io_fini(&devs[d]);
		if (devs[d].added) {
			qublk_ctrl_del_dev(&devs[d]);
		}

		qublk_ctrl_close(&devs[d]);
	}
}

/*
 * Append the active namespaces of the controller behind 'uri' to 'nsids', in
 * ascending order. Identify CNS 0x02 lists up to 1024 of those above the nsid
 * it is given; a full page is followed by the next one.
 *
 * The controller is closed again before returning. On uPCIe the last close
 * takes down the runtime and its heap, so the heap of the probe does not
 * limit the one the devices are opened with; it needs room for the admin
 * queues only.
 */
static int
nsids_read(const char *uri, const struct xnvme_opts *xopts, uint32_t **nsids, uint32_t *n)
{
	struct xnvme_opts probe = *xopts;
	uint32_t page[QUBLK_NSLIST_LEN];
	struct xnvme_dev *xdev;
	uint32_t prev = 0;
	void *buf;
	int err;

	probe.nsid = 0;
	probe.host_heap_size = xnvme_util_heap_size(1, 0);

	err = xnvme_dev_open_uri(uri, &probe, &xdev);
	if (err) {
		fprintf(stderr, "Failed: %s: cannot open the controller: %s\n", uri,
			strerror(-err));
		return err;
	}

	buf = xnvme_buf_alloc(xdev, sizeof(page));
	if (!buf) {
		err = errno ? -errno : -ENOMEM;
		fprintf(stderr, "Failed: %s: xnvme_buf_alloc(): %s\n", uri, strerror(-err));
		xnvme_dev_close(xdev);
		return err;
	}

	do {
		struct xnvme_cmd_ctx ctx;
		uint32_t count = 0, *grown;

		xnvme_dev_get_cmd_ctx(xdev, &ctx);
		ctx.cmd.common.cdw0 = xnvme_bits_set(
			ctx.cmd.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC,
			XNVME_SPEC_ADMIN_IDENTIFY_OPCODE);
		ctx.cmd.common.nsid = prev;
		ctx.cmd.common.cdw10 =
			xnvme_bits_set(ctx.cmd.common.cdw10, XNVME_SPEC_ADMIN_IDENTIFY_CDW10_CNS,
				       XNVME_SPEC_BASE_CNS_ACTIVE_NAMESPACE_ID_LIST);

		err = xnvme_buf_clear(buf, sizeof(page));
		if (!err) {
			err = xnvme_cmd_pass_admin(&ctx, buf, sizeof(page), NULL, 0x0);
			// A backend lacking the command may return a positive value
			if (err > 0 || (!err && xnvme_cmd_ctx_cpl_status(&ctx))) {
				err = -EIO;
			}
		}
		if (!err) {
			err = xnvme_buf_memcpy(page, buf, sizeof(page));
		}
		if (err) {
			fprintf(stderr, "Failed: %s: Identify active namespace list: %s\n", uri,
				strerror(-err));
			break;
		}

		while (count < QUBLK_NSLIST_LEN && page[count]) {
			count++;
		}
		if (!count) {
			break;
		}

		grown = realloc(*nsids, (*n + count) * sizeof(**nsids));
		if (!grown) {
			err = -ENOMEM;
			break;
		}
		memcpy(grown + *n, page, count * sizeof(*page));
		*nsids = grown;
		*n += count;

		// Ascending, so a controller repeating itself cannot loop here
		prev = (count == QUBLK_NSLIST_LEN && page[count - 1] > prev) ? page[count - 1] : 0;
	} while (prev);

	xnvme_buf_free(xdev, buf);
	xnvme_dev_close(xdev);

	return err;
}

static void
uris_free(char **uris, uint32_t n)
{
	for (uint32_t i = 0; uris && i < n; i++) {
		free(uris[i]);
	}
	free(uris);
}

/*
 * --all-namespaces: one URI per active namespace of each controller URI,
 * '<uri>?nsid=<nsid>', in URI order and then in nsid order
 */
static int
uris_expand(const char **posn, uint32_t nposn, const struct xnvme_opts *xopts, char ***uris,
	    uint32_t *nuris)
{
	char **out = NULL;
	uint32_t nout = 0;
	int err = 0;

	for (uint32_t p = 0; !err && p < nposn; p++) {
		char base[XNVME_IDENT_URI_LEN];
		// A trailing '/' before '?' is dropped by xnvme_cli_uri_parse()
		size_t len = strlen(posn[p]);
		const char *fmt = (len && posn[p][len - 1] == '/') ? "%s/?nsid=%u" : "%s?nsid=%u";
		uint32_t nsid = 0, *nsids = NULL, nn = 0;
		char **grown;
		int named;

		named = xnvme_cli_uri_parse(posn[p], base, sizeof(base), &nsid);
		if (named) {
			fprintf(stderr, "Error: %s: %s\n", posn[p],
				named > 0 ? "--all-namespaces takes a URI without '?nsid='"
					  : "expected <uri> without a query");
			err = -EINVAL;
			break;
		}

		err = nsids_read(posn[p], xopts, &nsids, &nn);
		if (!err && !nn) {
			fprintf(stderr, "Error: %s: no active namespace\n", posn[p]);
			err = -ENODEV;
		}

		if (!err) {
			grown = realloc(out, (nout + nn) * sizeof(*out));
			if (grown) {
				out = grown;
			} else {
				err = -ENOMEM;
			}
		}
		for (uint32_t i = 0; !err && i < nn; i++) {
			if (asprintf(&out[nout], fmt, posn[p], nsids[i]) < 0) {
				err = -ENOMEM;
				break;
			}
			nout++;
		}
		free(nsids);
	}

	if (err) {
		uris_free(out, nout);
		return err;
	}

	*uris = out;
	*nuris = nout;

	return 0;
}

// A URI that does not select its namespace by nsid, such as a block device,
// opens the same namespace for every nsid; serve none of them twice
static int
uris_check_nsid(char **uris, struct xnvme_dev **xdevs, uint32_t n)
{
	for (uint32_t d = 0; d < n; d++) {
		char base[XNVME_IDENT_URI_LEN];
		uint32_t nsid = 0;

		xnvme_cli_uri_parse(uris[d], base, sizeof(base), &nsid);
		if (xnvme_dev_get_nsid(xdevs[d]) != nsid) {
			fprintf(stderr,
				"Error: %s: opened namespace %u; --all-namespaces needs a URI "
				"that selects the namespace by nsid\n",
				uris[d], xnvme_dev_get_nsid(xdevs[d]));
			return -EINVAL;
		}
	}

	return 0;
}

static int
sub_serve(struct xnvme_cli *cli)
{
	struct xnvme_opts xopts = {0};
	struct qublk_thread *threads = NULL;
	struct qublk_dev *devs;
	struct xnvme_dev **xdevs;
	const char *be = cli->args.be;
	const char **uris = cli->args.posn;
	char **expanded = NULL;
	uint32_t ndevs = (uint32_t)cli->args.posn_count, nthreads = 0;
	uint32_t qdepth = QUBLK_DEFAULT_QDEPTH, nqueues = QUBLK_DEFAULT_NQUEUES;
	uint32_t want_max_io = 0;
	sigset_t blk;
	int err = 0, sig;

	xnvme_opts_set_defaults(&xopts);

	if (!cli->args.posn_count) {
		xnvme_cli_perr("Error: at least one device URI is required", -EINVAL);
		return -EINVAL;
	}

	// Options are optional; only override the defaults for the ones actually given
	if (cli->given[XNVME_CLI_OPT_QDEPTH]) {
		qdepth = cli->args.qdepth;
	}

	if (cli->given[XNVME_CLI_OPT_NQUEUES]) {
		nqueues = cli->args.nqueues;
	}

	if (cli->given[XNVME_CLI_OPT_MAX_IO_BYTES]) {
		want_max_io = cli->args.max_io_bytes;
	}

	// Half of UBLK_MAX_QUEUE_DEPTH: xnvme_queue_init() requires a capacity
	// strictly below 4096, so a qdepth of 4096 would fail only after ADD_DEV
	if (!xnvme_is_pow2(qdepth) || qdepth > (UBLK_MAX_QUEUE_DEPTH / 2)) {
		xnvme_cli_perr("Error: --qdepth must be a power of 2 and within limits", -EINVAL);
		return -EINVAL;
	}

	if (!nqueues || nqueues > UBLK_MAX_NR_QUEUES) {
		xnvme_cli_perr("Error: --nqueues is out of range", -EINVAL);
		return -EINVAL;
	}

	// max_io_buf is rounded down to a page multiple below; anything smaller
	// than a page would round to zero
	if (cli->given[XNVME_CLI_OPT_MAX_IO_BYTES] &&
	    want_max_io < (uint32_t)sysconf(_SC_PAGESIZE)) {
		xnvme_cli_perr("Error: --max-io-bytes must be at least the page size", -EINVAL);
		return -EINVAL;
	}

	xnvme_cli_to_opts(cli, &xopts);
	xopts.rdwr = 1;

	// Before any device opens, since an open on a GPU backend allocates the GPU heap;
	// dev_init() checks the backend that the open selected when --be is not given
	err = be_check(uris[0], xopts.be);
	if (err) {
		return err;
	}

	// Before anything sized by the number of devices
	if (cli->args.all_namespaces) {
		err = uris_expand(cli->args.posn, ndevs, &xopts, &expanded, &ndevs);
		if (err) {
			return err;
		}
		uris = (const char **)expanded;
	}

	// The identifier becomes the ublk minor; cap it accordingly (MINORBITS)
	if (cli->given[XNVME_CLI_OPT_DEV_ID] &&
	    (uint64_t)cli->args.dev_id + ndevs - 1 >= (1u << 20)) {
		xnvme_cli_perr("Error: --dev-id is out of range", -EINVAL);
		err = -EINVAL;
		goto exit;
	}

	if (cli->args.ncpus > (uint64_t)ndevs * nqueues) {
		xnvme_cli_perr("Error: more CPUs than queues", -EINVAL);
		err = -EINVAL;
		goto exit;
	}

	// A thread's io_uring needs one entry per tag of each of its queues
	if (cli->args.ncpus &&
	    qdepth * (((uint64_t)ndevs * nqueues + cli->args.ncpus - 1) / cli->args.ncpus) >
		    QUBLK_MAX_RING_ENTRIES) {
		xnvme_cli_perr("Error: too many queues per CPU for --qdepth", -EINVAL);
		err = -EINVAL;
		goto exit;
	}

	// All devices share the uPCIe heap, which holds the I/O buffers of every
	// queue. The heap is created when the first device opens, before MDTS is
	// known, so size it for the largest buffer size allowed
	xopts.host_heap_size = xnvme_util_heap_size(
		(size_t)ndevs * nqueues,
		(size_t)qdepth * (want_max_io ? want_max_io : QUBLK_DEFAULT_MAX_IO_CAP));

	devs = calloc(ndevs, sizeof(*devs));
	if (!devs) {
		xnvme_cli_perr("Failed: calloc()", -ENOMEM);
		err = -ENOMEM;
		goto exit;
	}

	err = xnvme_cli_dev_open_multi(uris, (int)ndevs, &xopts, &xdevs);
	if (err) {
		free(devs);
		goto exit;
	}

	if (expanded) {
		err = uris_check_nsid(expanded, xdevs, ndevs);
		if (err) {
			xnvme_cli_dev_close_multi(xdevs, (int)ndevs);
			free(devs);
			goto exit;
		}
	}

	for (uint32_t d = 0; d < ndevs; d++) {
		devs[d].xdev = xdevs[d];
		devs[d].uri = uris[d];
		devs[d].ctrl_fd = -1;
		devs[d].ublkc_fd = -1;
		devs[d].dev_id = cli->given[XNVME_CLI_OPT_DEV_ID] ? (int)(cli->args.dev_id + d)
								  : QUBLK_DEFAULT_DEV_ID;
		devs[d].nqueues = nqueues;
		devs[d].qdepth = qdepth;
		devs[d].flags = UBLK_F_CMD_IOCTL_ENCODE;
		if (cli->args.user_copy) {
			devs[d].user_copy = 1;
			devs[d].flags |= UBLK_F_USER_COPY;
		}
	}

	for (uint32_t d = 0; d < ndevs; d++) {
		err = dev_init(&devs[d], want_max_io);
		if (err) {
			goto teardown;
		}
	}

	setvbuf(stderr, NULL, _IOLBF, 0);

	// Without a handler, xnvme_cuse_stop()'s SIGUSR1 would terminate the process
	{
		struct sigaction sa = {0};

		sa.sa_handler = sigusr1_noop;
		sigaction(SIGUSR1, &sa, NULL);
	}

	sigemptyset(&blk);
	sigaddset(&blk, SIGINT);
	sigaddset(&blk, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &blk, NULL);

	for (uint32_t d = 0; d < ndevs; d++) {
		err = dev_add(&devs[d], be);
		if (err) {
			goto teardown;
		}
	}

	// Only once every device's qublk_io_init() has run: that and a running session's
	// ioctl dispatch both reach the backend's per-process state, unserialized
	for (uint32_t d = 0; !cli->args.no_cuse && d < ndevs; d++) {
		dev_add_cuse(&devs[d]);
	}

	err = qublk_io_threads_start(devs, ndevs, cli->args.cpus, cli->args.ncpus, &threads,
				     &nthreads);
	if (err) {
		goto teardown;
	}

	for (uint32_t d = 0; d < ndevs; d++) {
		err = qublk_ctrl_start_dev(&devs[d]);
		if (err) {
			goto teardown;
		}

		devs[d].started = 1;
		if (devs[d].cuse) {
			fprintf(stderr,
				"qublk: /dev/ublkb%d and /dev/ublkb%d-nvme ready (Ctrl-C to "
				"stop)\n",
				devs[d].dev_id, devs[d].dev_id);
		} else {
			fprintf(stderr, "qublk: /dev/ublkb%d ready (Ctrl-C to stop)\n",
				devs[d].dev_id);
		}
	}

	sigwait(&blk, &sig);
	fprintf(stderr, "qublk: stopping (signal %d)\n", sig);

teardown:
	devs_teardown(devs, ndevs, threads, nthreads);
	xnvme_cli_dev_close_multi(xdevs, (int)ndevs);
	free(devs);
exit:
	uris_free(expanded, ndevs);
	return err;
}

static int
sub_del(struct xnvme_cli *cli)
{
	struct qublk_dev dev = {
		.ctrl_fd = -1,
	};
	int rc;

	if (!cli->given[XNVME_CLI_OPT_DEV_ID]) {
		xnvme_cli_perr("Error: --dev-id is required", -EINVAL);
		return -EINVAL;
	}

	if (cli->args.dev_id >= (1u << 20)) {
		xnvme_cli_perr("Error: --dev-id is out of range", -EINVAL);
		return -EINVAL;
	}

	dev.dev_id = (int)cli->args.dev_id;

	rc = qublk_ctrl_open(&dev);
	if (rc < 0) {
		return rc;
	}

	// A device left behind by a killed server is usually still live; STOP_DEV
	// makes the kernel abort its pending requests so DEL_DEV can proceed. On a
	// device that is already stopped it fails, which is fine to ignore.
	qublk_ctrl_stop_dev(&dev);
	rc = qublk_ctrl_del_dev(&dev);
	qublk_ctrl_close(&dev);
	if (rc == 0) {
		fprintf(stderr, "qublk: deleted ublk dev id=%d\n", dev.dev_id);
	}

	return rc;
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"serve",
		"Serve a ublk block-device for each of the given xNVMe devices",
		"Serve a ublk block-device for each of the given xNVMe devices",
		sub_serve,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DEV_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_MAX_IO_BYTES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPUMASK, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_NO_CUSE, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_USER_COPY, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_ALL_NAMESPACES, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
	{
		"del",
		"Delete a ublk device left behind by a killed server",
		"Delete a ublk device left behind by a killed server",
		sub_del,
		{
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_DEV_ID, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "qublk - ublk server backed by xNVMe",
	.vcs = XNVME_VCS_TAG,
	.descr_short = "Expose an xNVMe device as a ublk block-device",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
