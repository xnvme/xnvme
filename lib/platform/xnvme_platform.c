// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_cref.h>
#include <xnvme_dev.h>
#include <xnvme_lock.h>
#include <xnvme_platform.h>
#include <xnvme_be_state.h>

#define XNVME_MAX_NS_LIST_SIZE 1024
#define XNVME_DISCOVERY_MAX_ENTRY_COUNT 16

struct xnvme_platform *g_xnvme_platform =
#if defined(XNVME_PLATFORM_LINUX_ENABLED)
	&g_xnvme_platform_linux;
#elif defined(XNVME_PLATFORM_FREEBSD_ENABLED)
	&g_xnvme_platform_freebsd;
#elif defined(XNVME_PLATFORM_MACOS_ENABLED)
	&g_xnvme_platform_macos;
#elif defined(XNVME_PLATFORM_WINDOWS_ENABLED)
	&g_xnvme_platform_windows;
#else
#error "No platform enabled. Define one of XNVME_PLATFORM_{LINUX,FREEBSD,MACOS,WINDOWS}_ENABLED"
#endif

/**
 * Resolve the memory backend for a backend config, applying user overrides.
 *
 * When the user requests a specific memory backend via opts->mem and it differs
 * from the config default, search the config's mem_overrides list for a match.
 *
 * @param be Backend instance to update with the resolved memory backend
 * @param cfg Backend config providing default and override memory backends
 * @param opts User options, may request a specific memory backend via opts->mem
 *
 * @return 0 on success (default matches or override found), -1 when no match
 */
static int
_dev_open_resolve_mem(struct xnvme_be *be, const struct xnvme_be_config *cfg,
		      const struct xnvme_opts *opts)
{
	if (!opts || !opts->mem[0] || !strcmp(opts->mem, cfg->mem->id)) {
		return 0;
	}

	if (cfg->mem_overrides) {
		for (int j = 0; cfg->mem_overrides[j]; ++j) {
			if (!strcmp(cfg->mem_overrides[j]->id, opts->mem)) {
				be->mem = *cfg->mem_overrides[j];
				return 0;
			}
		}
	}

	XNVME_DEBUG("INFO: skipping config; no mem override '%s'", opts->mem);
	return -1;
}

/**
 * Initialize a controller reference for the device, reusing an existing one
 * or creating a new one via ctrlr_init.
 *
 * Looks up an existing cref for the URI and config name. When none exists,
 * checks for conflicts with other backend configs, initializes a new controller,
 * and inserts it into the cref table. On success, stores the controller
 * pointer in the ctrlr member of the backend state.
 *
 * @param dev Device being opened
 * @param be Backend instance with dev operations
 * @param cfg Backend config for cref keying
 *
 * @return 0 on success, negative errno on failure
 */
static int
_dev_open_init_cref(struct xnvme_dev *dev, struct xnvme_be *be, const struct xnvme_be_config *cfg)
{
	const struct xnvme_be_cref_entry *cref;
	void *ctrlr;
	int err;

	if (!be->dev.ctrlr_init) {
		return be->dev.dev_open(dev);
	}

	cref = xnvme_be_cref_get(dev->ident.uri);
	if (cref) {
		// Controller state is keyed by backend name, except that upcie variants
		// share controller state and accept each other's crefs despite the
		// inexact name match.
		if (strcmp(cref->be_name, cfg->attr.name) != 0 &&
		    !(strstr(cref->be_name, "upcie") && strstr(cfg->attr.name, "upcie"))) {
			xnvme_be_cref_put(cref->ctrlr);
			XNVME_DEBUG("FAILED: uri '%s' claimed by another backend config",
				    dev->ident.uri);
			return -EBUSY;
		}

		ctrlr = cref->ctrlr;
		goto ctrlr_ready;
	}

	ctrlr = be->dev.ctrlr_init(dev);
	if (!ctrlr) {
		XNVME_DEBUG("FAILED: ctrlr_init for uri '%s'", dev->ident.uri);
		return errno ? -errno : -EIO;
	}

	err = xnvme_be_cref_insert(dev->ident.uri, cfg->attr.name, ctrlr, be->dev.ctrlr_term);
	if (err) {
		XNVME_DEBUG("FAILED: cref_insert for uri '%s'", dev->ident.uri);
		be->dev.ctrlr_term(ctrlr);
		return err;
	}

ctrlr_ready:
	xnvme_be_state_of(be)->ctrlr = ctrlr;

	err = be->dev.dev_open(dev);
	if (err) {
		xnvme_be_cref_put(ctrlr);
	}

	return err;
}

/**
 * Attempt to open a device using a specific backend config.
 *
 * Instantiates the backend from the config, resolves memory backend overrides,
 * initializes controller references if needed, and calls dev_open. On success,
 * backfills opts with the selected backend names.
 *
 * @param dev Device to open
 * @param cfg Backend config to try
 * @param opts User-provided options
 *
 * @return 0 on success, negative errno on failure
 */
static int
_dev_open_try_config(struct xnvme_dev *dev, const struct xnvme_be_config *cfg,
		     struct xnvme_opts *opts)
{
	struct xnvme_be be = {0};
	int err;

	be.async = *cfg->async;
	be.sync = *cfg->sync;
	be.admin = *cfg->admin;
	be.dev = *cfg->dev;
	be.mem = *cfg->mem;
	be.attr = cfg->attr;

	if (_dev_open_resolve_mem(&be, cfg, opts)) {
		return -EINVAL;
	}

	dev->be = be;
	dev->opts = *opts;
	dev->opts.spdk_fabrics = 0; ///< Assigned by the spdk backend; a caller's value is not kept

	XNVME_DEBUG("INFO: selected config: be='%s' async='%s' sync='%s'", cfg->attr.name,
		    cfg->async->id, cfg->sync->id);

	err = _dev_open_init_cref(dev, &dev->be, cfg);
	if (err) {
		return err;
	}

	XNVME_DEBUG("INFO: obtained device handle");
	snprintf(dev->opts.be, sizeof(dev->opts.be), "%s", dev->be.attr.name);
	snprintf(dev->opts.admin, sizeof(dev->opts.admin), "%s", dev->be.admin.id);
	snprintf(dev->opts.sync, sizeof(dev->opts.sync), "%s", dev->be.sync.id);
	snprintf(dev->opts.async, sizeof(dev->opts.async), "%s", dev->be.async.id);
	snprintf(dev->opts.mem, sizeof(dev->opts.mem), "%s", dev->be.mem.id);
	snprintf(dev->opts.dev, sizeof(dev->opts.dev), "%s", g_xnvme_platform->name);

	return 0;
}

/**
 * Open a device by iterating platform backend configs until one succeeds.
 *
 * Classifies the URI to determine device capabilities, then tries each
 * registered backend config that matches the user-provided backend options.
 * Stops on the first successful open, on permission errors, or when a
 * caps-matched config fails.
 *
 * @param dev Device to open, with ident.uri already set
 * @param opts User-provided options for backend selection
 *
 * @return 0 on success, negative errno on failure (-ENXIO when no config matches, -ENOTSUP
 * when only configs that cannot share a controller do and sharing was asked for)
 */
int
xnvme_platform_dev_open(struct xnvme_dev *dev, struct xnvme_opts *opts)
{
	uint32_t uri_cap = 0;
	int unshared = 0;
	int err = 0;

	if (g_xnvme_platform->classify) {
		uri_cap = g_xnvme_platform->classify(dev->ident.uri);
	}

	XNVME_DEBUG("INFO: uri='%s' classified cap=0x%x", dev->ident.uri, uri_cap);

	for (int i = 0; g_xnvme_platform->backends[i]; ++i) {
		const struct xnvme_be_config *cfg = g_xnvme_platform->backends[i];

		if (opts && opts->be[0] && strcmp(opts->be, cfg->attr.name) &&
		    strcmp(opts->be, g_xnvme_platform->name)) {
			continue;
		}
		if (opts && opts->async[0] && strcmp(opts->async, cfg->async->id)) {
			continue;
		}
		if (opts && opts->sync[0] && strcmp(opts->sync, cfg->sync->id)) {
			continue;
		}
		if (opts && opts->admin[0] && strcmp(opts->admin, cfg->admin->id)) {
			continue;
		}
		if (uri_cap && !(cfg->attr.caps & uri_cap)) {
			XNVME_DEBUG("INFO: skipping config '%s'; caps 0x%x vs uri 0x%x",
				    cfg->attr.descr, cfg->attr.caps, uri_cap);
			continue;
		}
		/* Skipped rather than tried, since a caps-matched config that fails
		 * ends the search and a backend later in the list may share */
		if (opts && (opts->shm_id || opts->homi_id) &&
		    !(cfg->attr.caps & XNVME_BE_CAP_CTRLR_SHARING)) {
			XNVME_DEBUG("INFO: skipping config '%s'; it cannot share a controller",
				    cfg->attr.descr);
			unshared = 1;
			continue;
		}

		err = _dev_open_try_config(dev, cfg, opts);
		if (!err) {
			return 0;
		}

		if (err == -EPERM || err == EPERM) {
			XNVME_DEBUG("FAILED: permission-error; stop trying");
			return err;
		}

		if (uri_cap) {
			XNVME_DEBUG("FAILED: caps-matched config returned err: %d", err);
			return err;
		}

		XNVME_DEBUG("INFO: skipping config due to err: %d", err);
	}

	XNVME_DEBUG("FAILED: no config for uri: '%s'", dev->ident.uri);

	return err ? err : (unshared ? -ENOTSUP : -ENXIO);
}

struct enumerate_scan_ctx {
	struct xnvme_opts *opts;
	xnvme_enumerate_cb cb_func;
	void *cb_args;
	void *anchor;
};

/**
 * Open controller with nsid=0, send Identify Active Namespace List,
 * then open each namespace and invoke ctx->cb_func.
 *
 * On the first enumerated controller (ctx->anchor still NULL), take one extra
 * reference and store the controller handle in ctx->anchor. The runtime
 * environment is shared and reference-counted across controllers, so holding
 * one extra reference keeps it initialized while the remaining controllers are
 * opened and closed — avoiding a teardown and re-init per controller. The
 * caller releases the reference with xnvme_be_cref_put() once enumeration
 * completes.
 */
static int
_enumerate_controller(const char *uri, const char *kernel_driver, struct enumerate_scan_ctx *ctx)
{
	struct xnvme_opts ctrlr_opts = *ctx->opts;
	struct xnvme_dev *ctrlr_dev;
	void *idfy_buf;
	struct xnvme_cmd_ctx cmd_ctx;
	struct xnvme_cmd_prep_adm_identify_args idfy = {
		.cns = XNVME_SPEC_BASE_CNS_ACTIVE_NAMESPACE_ID_LIST,
	};
	uint32_t nslist[XNVME_MAX_NS_LIST_SIZE];
	size_t buf_size;
	int err;

	ctrlr_opts.nsid = 0;
	err = xnvme_dev_open_uri(uri, &ctrlr_opts, &ctrlr_dev);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_dev_open_uri(%s) for controller", uri);
		return err;
	}

	if (kernel_driver) {
		snprintf(ctrlr_dev->ident.kernel_driver, sizeof(ctrlr_dev->ident.kernel_driver),
			 "%s", kernel_driver);
	}

	buf_size = sizeof(nslist);
	idfy_buf = xnvme_buf_alloc(ctrlr_dev, buf_size);
	if (!idfy_buf) {
		XNVME_DEBUG("FAILED: xnvme_buf_alloc()");
		xnvme_dev_close(ctrlr_dev);
		return -ENOMEM;
	}

	err = xnvme_buf_clear(idfy_buf, buf_size);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_buf_clear(), err: %d", err);
		xnvme_buf_free(ctrlr_dev, idfy_buf);
		xnvme_dev_close(ctrlr_dev);
		return err;
	}

	xnvme_dev_get_cmd_ctx(ctrlr_dev, &cmd_ctx);
	err = xnvme_cmd_prep_adm_identify(&cmd_ctx.cmd, &idfy);
	if (!err) {
		err = xnvme_cmd_pass_admin(&cmd_ctx, idfy_buf, buf_size, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&cmd_ctx)) {
		XNVME_DEBUG("FAILED: Identify Active NS List, err: %d", err);
		xnvme_buf_free(ctrlr_dev, idfy_buf);
		xnvme_dev_close(ctrlr_dev);
		return err ? err : -EIO;
	}

	// Copy data out of IO buffer, since this can be CUDA memory
	err = xnvme_buf_memcpy(nslist, idfy_buf, buf_size);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_buf_memcpy(), err: %d", err);
		goto exit;
	}
	for (int i = 0; i < XNVME_MAX_NS_LIST_SIZE && nslist[i]; ++i) {
		struct xnvme_opts ns_opts = *ctx->opts;
		struct xnvme_dev *ns_dev;

		ns_opts.nsid = nslist[i];

		if (xnvme_dev_open_uri(uri, &ns_opts, &ns_dev)) {
			XNVME_DEBUG("FAILED: xnvme_dev_open_uri(%s, nsid=%u)", uri, nslist[i]);
			continue;
		}

		if (kernel_driver) {
			snprintf(ns_dev->ident.kernel_driver, sizeof(ns_dev->ident.kernel_driver),
				 "%s", kernel_driver);
		}

		if (ctx->cb_func(ns_dev, ctx->cb_args)) {
			xnvme_dev_close(ns_dev);
		}
	}

exit:
	xnvme_buf_free(ctrlr_dev, idfy_buf);

	if (!ctx->anchor) {
		const struct xnvme_be_cref_entry *cref;

		xnvme_lock();
		cref = xnvme_be_cref_get(uri);
		if (cref) {
			ctx->anchor = cref->ctrlr;
		}
		xnvme_unlock();
	}
	xnvme_dev_close(ctrlr_dev);
	return 0;
}

#ifdef XNVME_PLATFORM_LINUX_ENABLED
// This function fetches at most XNVME_DISCOVERY_MAX_ENTRY_COUNT discovery log entries. Entries
// beyond that are not fetched, and the generation counter of the log page is not checked.
static int
_enumerate_discovery_controller(const char *uri, const char *kernel_driver,
				struct enumerate_scan_ctx *ctx)
{
	// Implementation for enumerating discovery controllers goes here
	struct xnvme_opts ctrlr_opts = *ctx->opts;
	struct xnvme_dev *ctrlr_dev;
	struct xnvme_cmd_ctx cmd_ctx = {0};
	struct xnvme_cmd_prep_adm_get_log_page_args args = {
		.lid = XNVME_SPEC_BASE_LOG_PAGE_DISCOVERY,
	};
	struct xnvme_spec_base_log_discovery *log;
	struct xnvme_spec_base_discovery_log_page_entry *entry;
	struct xnvme_spec_base_discovery_log_page_entry *pages;
	char orig_subnqn[sizeof(ctx->opts->subnqn)];
	size_t buf_size;
	uint64_t numrec;
	int err;

	if (ctx->opts->subnqn[0] && !strstr(ctx->opts->subnqn, "discovery")) {
		// use the controller-direct method of enumeration when the subnqn is not a
		// discovery subnqn
		return _enumerate_controller(uri, kernel_driver, ctx);
	}

	if (strcasecmp(ctx->opts->be, "spdk") == 0) {
		// redirect to the old mechanism for SPDK
		return _enumerate_controller(uri, kernel_driver, ctx);
	}

	ctrlr_opts.nsid = 0;
	if (!ctrlr_opts.subnqn[0]) {
		snprintf(ctrlr_opts.subnqn, sizeof(ctrlr_opts.subnqn), "%s", XNVME_DISCOVERY_NQN);
	}
	err = xnvme_dev_open_uri(uri, &ctrlr_opts, &ctrlr_dev);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_dev_open_uri(%s) for controller", uri);
		return err;
	}

	if (strcasecmp(ctrlr_dev->be.attr.name, "spdk") == 0) {
		// redirect to the old mechanism for SPDK
		xnvme_dev_close(ctrlr_dev);
		return _enumerate_controller(uri, kernel_driver, ctx);
	}

	if (kernel_driver) {
		snprintf(ctrlr_dev->ident.kernel_driver, sizeof(ctrlr_dev->ident.kernel_driver),
			 "%s", kernel_driver);
	}

	buf_size = sizeof(*log) + sizeof(*entry) * XNVME_DISCOVERY_MAX_ENTRY_COUNT;
	log = xnvme_buf_alloc(ctrlr_dev, buf_size);
	if (!log) {
		XNVME_DEBUG("FAILED: xnvme_buf_alloc()");
		xnvme_dev_close(ctrlr_dev);
		return -ENOMEM;
	}

	err = xnvme_buf_clear(log, buf_size);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_buf_clear(), err: %d", err);
		xnvme_buf_free(ctrlr_dev, log);
		xnvme_dev_close(ctrlr_dev);
		return err;
	}

	xnvme_dev_get_cmd_ctx(ctrlr_dev, &cmd_ctx);
	args.numd = (uint32_t)(buf_size / sizeof(uint32_t)) - 1;
	err = xnvme_cmd_prep_adm_get_log_page(&cmd_ctx.cmd, &args);
	if (!err) {
		err = xnvme_cmd_pass_admin(&cmd_ctx, log, buf_size, NULL, 0);
	}
	if (err || xnvme_cmd_ctx_cpl_status(&cmd_ctx)) {
		XNVME_DEBUG("FAILED: Get Discovery Log, err: %d", err);
		xnvme_buf_free(ctrlr_dev, log);
		xnvme_dev_close(ctrlr_dev);
		return err ? err : -EIO;
	}

	if (!log->numrec) {
		XNVME_DEBUG("INFO: No discovery log entries found");
		goto exit;
	}

	// numrec is controlled by the target, only the first page of entries was fetched
	numrec = log->numrec;
	if (numrec > XNVME_DISCOVERY_MAX_ENTRY_COUNT) {
		numrec = XNVME_DISCOVERY_MAX_ENTRY_COUNT;
	}

	pages = xnvme_buf_virt_alloc(0x1000, buf_size);
	if (!pages) {
		XNVME_DEBUG("FAILED: xnvme_buf_virt_alloc()");
		goto exit;
	}

	// Copy data out of IO buffer, since this can be CUDA memory
	// The entries follow the header of the log page
	err = xnvme_buf_memcpy(pages, (char *)log + sizeof(*log), numrec * sizeof(*pages));
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_buf_memcpy(), err: %d", err);
		goto free_pages;
	}

	snprintf(orig_subnqn, sizeof(orig_subnqn), "%s", ctx->opts->subnqn);
	for (uint64_t i = 0; i < numrec; ++i) {
		size_t len;

		entry = &pages[i];

		// The target controls these bytes, so the copy stops at the size of the option
		len = strnlen((const char *)entry->subnqn, sizeof(ctx->opts->subnqn) - 1);
		memcpy(ctx->opts->subnqn, entry->subnqn, len);
		ctx->opts->subnqn[len] = '\0';
		_enumerate_controller(uri, kernel_driver, ctx);
	}
	snprintf(ctx->opts->subnqn, sizeof(ctx->opts->subnqn), "%s", orig_subnqn);

free_pages:
	xnvme_buf_virt_free(pages);
exit:
	xnvme_buf_free(ctrlr_dev, log);

	if (!ctx->anchor) {
		const struct xnvme_be_cref_entry *cref = xnvme_be_cref_get(uri);

		if (cref) {
			ctx->anchor = cref->ctrlr;
		}
	}
	xnvme_dev_close(ctrlr_dev);
	return 0;
}
#endif

static int
enumerate_controller(const char *uri, const char *kernel_driver, struct enumerate_scan_ctx *ctx)
{
#ifdef XNVME_PLATFORM_LINUX_ENABLED
	uint32_t cap = g_xnvme_platform->classify ? g_xnvme_platform->classify(uri) : 0;

	if (cap & (XNVME_BE_CAP_NVME_TCP | XNVME_BE_CAP_NVME_RDMA)) {
		return _enumerate_discovery_controller(uri, kernel_driver, ctx);
	}
#endif
	return _enumerate_controller(uri, kernel_driver, ctx);
}

/**
 * Returns true when the controller is bound to the kernel NVMe driver.
 * Scan reports namespace idents for these, so enumerate handles them via
 * dev_open. Named "nvme" on both Linux and FreeBSD.
 */
static int
is_kernel_nvme_driver(const char *kernel_driver)
{
	return !strcmp(kernel_driver, "nvme");
}

static int
enumerate_scan_cb(const struct xnvme_ident *ident, void *cb_args)
{
	struct enumerate_scan_ctx *ctx = cb_args;

	/**
	 * Controllers bound to the kernel NVMe driver are skipped — scan
	 * reports their namespace idents separately and those are handled
	 * via dev_open below. Controllers NOT on the kernel driver (e.g.
	 * vfio-pci, nic_uio, uio_pci_generic) have no /dev/ namespace
	 * idents, so open the controller and iterate namespaces via Identify.
	 */
	if (ident->dtype == XNVME_DEV_TYPE_NVME_CONTROLLER) {
		if (!is_kernel_nvme_driver(ident->kernel_driver)) {
			enumerate_controller(ident->uri, ident->kernel_driver, ctx);
		}
		return 0;
	}

	{
		struct xnvme_opts opts = *ctx->opts;
		struct xnvme_dev *dev;

		if (!opts.nsid) {
			opts.nsid = ident->nsid ? ident->nsid : 1;
		}

		if (xnvme_dev_open_uri(ident->uri, &opts, &dev)) {
			XNVME_DEBUG("FAILED: xnvme_dev_open_uri(%s)", ident->uri);
			return 0;
		}

		snprintf(dev->ident.kernel_driver, sizeof(dev->ident.kernel_driver), "%s",
			 ident->kernel_driver);

		if (ctx->cb_func(dev, ctx->cb_args)) {
			xnvme_dev_close(dev);
		}
	}

	return 0;
}

/**
 * Enumerate devices on the platform, opening each and invoking cb_func.
 *
 * When sys_uri is NULL, scans all local devices via the platform scan callback.
 * When sys_uri is provided (e.g. for fabrics), delegates directly to
 * enumerate_controller to iterate namespaces on the target controller.
 *
 * @param sys_uri System URI to enumerate, or NULL for local scan
 * @param opts Options for backend selection, or NULL for defaults
 * @param cb_func Callback invoked for each successfully opened device
 * @param cb_args Opaque argument passed through to cb_func
 *
 * @return 0 on success, negative errno on failure
 */
int
xnvme_platform_enumerate(const char *sys_uri, struct xnvme_opts *opts, xnvme_enumerate_cb cb_func,
			 void *cb_args)
{
	struct xnvme_opts opts_default = {0};
	int err;

	xnvme_opts_set_defaults(&opts_default);

	if (!opts) {
		opts = &opts_default;
	}

	struct enumerate_scan_ctx ctx = {
		.opts = opts,
		.cb_func = cb_func,
		.cb_args = cb_args,
	};

	if (!sys_uri) {
		err = g_xnvme_platform->scan(NULL, opts, enumerate_scan_cb, &ctx);
	} else {
		/** Fabrics / explicit sys_uri: delegate directly to enumerate_controller */
		err = enumerate_controller(sys_uri, NULL, &ctx);
	}

	/** Release the controller pinned open across enumeration, if any */
	if (ctx.anchor) {
		xnvme_lock();
		xnvme_be_cref_put(ctx.anchor);
		xnvme_unlock();
	}

	return err;
}

int
xnvme_scan(const char *sys_uri, struct xnvme_opts *opts, xnvme_scan_cb cb_func, void *cb_args)
{
	return g_xnvme_platform->scan(sys_uri, opts, cb_func, cb_args);
}

int
xnvme_enumerate(const char *sys_uri, struct xnvme_opts *opts, xnvme_enumerate_cb cb_func,
		void *cb_args)
{
	return g_xnvme_platform->enumerate(sys_uri, opts, cb_func, cb_args);
}
