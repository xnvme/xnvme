// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <dirent.h>
#include <inttypes.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <libxnvme.h>
#include <xnvme_vcs.h>
#include "xnvme_cmd.h"

int
enumerate_cb(struct xnvme_dev *dev, void *cb_args)
{
	uint32_t *ns_count_ref = cb_args;
	const struct xnvme_ident *ident;

	if (*ns_count_ref == 0) {
		fprintf(stdout, "\n");
	}

	ident = xnvme_dev_get_ident(dev);
	fprintf(stdout, "  - {");
	xnvme_ident_yaml(stdout, ident, 0, ", ", 0);
	fprintf(stdout, "}\n");

	*ns_count_ref = *ns_count_ref + 1;

	return XNVME_ENUMERATE_DEV_CLOSE;
}

int
listing_cb(struct xnvme_dev *dev, void *cb_args)
{
	struct xnvme_cli_enumeration *list = cb_args;
	const struct xnvme_ident *ident;

	ident = xnvme_dev_get_ident(dev);
	if (xnvme_cli_enumeration_append(list, ident)) {
		XNVME_DEBUG("FAILED: adding ident");
	}

	return XNVME_ENUMERATE_DEV_CLOSE;
}

static int
sub_listing(struct xnvme_cli *cli)
{
	struct xnvme_cli_enumeration *listing = NULL;
	struct xnvme_opts opts = {0};
	int err;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}

	err = xnvme_cli_enumeration_alloc(&listing, 100);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_cli_enumeration_alloc()");
		return err;
	}

	err = xnvme_enumerate(cli->args.sys_uri, &opts, *listing_cb, listing);
	if (err) {
		xnvme_cli_perr("xnvme_enumerate()", err);
		goto exit;
	}

	xnvme_cli_enumeration_pp(listing, XNVME_PR_DEF);

exit:
	xnvme_buf_virt_free(listing);

	return err;
}

static int
sub_enumerate(struct xnvme_cli *cli)
{
	struct xnvme_opts opts = {0};
	uint32_t ns_count = 0;
	int err = 0;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}

	fprintf(stdout, "xnvme_cli_enumeration:");

	err = xnvme_enumerate(cli->args.sys_uri, &opts, *enumerate_cb, &ns_count);
	if (err) {
		xnvme_cli_perr("xnvme_enumerate()", err);
		return err;
	}

	if (ns_count == 0) {
		fprintf(stdout, " ~\n");
	}

	return 0;
}

static int
scan_cb(const struct xnvme_ident *ident, void *cb_args)
{
	uint32_t *count_ref = cb_args;

	if (*count_ref == 0) {
		fprintf(stdout, "\n");
	}

	fprintf(stdout, "  - {");
	xnvme_ident_yaml(stdout, ident, 0, ", ", 0);
	fprintf(stdout, "}\n");

	*count_ref = *count_ref + 1;

	return 0;
}

static int
sub_scan(struct xnvme_cli *cli)
{
	struct xnvme_opts opts = {0};
	uint32_t count = 0;
	int err = 0;

	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		return err;
	}

	fprintf(stdout, "xnvme_scan:");

	err = xnvme_scan(cli->args.sys_uri, &opts, scan_cb, &count);
	if (err) {
		xnvme_cli_perr("xnvme_scan()", err);
		return err;
	}

	if (count == 0) {
		fprintf(stdout, " ~\n");
	}

	return 0;
}

static int
sub_info(struct xnvme_cli *cli)
{
	struct xnvme_dev *dev = cli->args.dev;
	int err;

	err = xnvme_dev_derive_geo(dev);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_dev_derive_geo(), err: %d", err);
		return err;
	}

	xnvme_dev_pr(dev, XNVME_PR_DEF);

	return 0;
}

//
// Command-Line Interface (CLI) definition
//
static struct xnvme_cli_sub g_subs[] = {
	{
		"list",
		"List devices on the system",
		"List devices on the system",
		sub_listing,
		{
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_SYS_URI, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_FLAGS, XNVME_CLI_LOPT},

			XNVME_CLI_CORE_OPTS,
		},
	},
	{
		"enum",
		"Enumerate devices on the system",
		"Enumerate devices on the system",
		sub_enumerate,
		{
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_SYS_URI, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_FLAGS, XNVME_CLI_LOPT},

			XNVME_CLI_CORE_OPTS,
		},
	},
	{
		"scan",
		"Scan for devices without opening them",
		"Scan for devices without opening them",
		sub_scan,
		{
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_SYS_URI, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_FLAGS, XNVME_CLI_LOPT},

			XNVME_CLI_CORE_OPTS,
		},
	},
	{
		"info",
		"Retrieve derived information for given device",
		"Retrieve derived information for given device",
		sub_info,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},

			XNVME_CLI_ASYNC_OPTS,
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "xNVMe - Cross-platform NVMe utility",
	.vcs = XNVME_VCS_TAG,
	.descr_short =
		"Find NVMe devices, inspect and benchmark them, and manage userspace drivers",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

#ifdef XNVME_PLATFORM_WINDOWS_ENABLED
#include <process.h>
#define CLI_PATH_SEP ';'
#define CLI_EXE_SUFFIX ".exe"
#else
#define CLI_PATH_SEP ':'
#define CLI_EXE_SUFFIX ""
#endif

#define CLI_PROG_PREFIX "xnvme-"
#define CLI_EXTENSION_SUFFIX ".extension"
#define CLI_TEST_PREFIX "xnvme-test-"
#define CLI_EXAMPLE_PREFIX "xnvme-example-"
#define CLI_NAMES_MAX 256

struct cli_listed {
	const char *name;
	const char *descr;
};

static const struct cli_listed g_cli_listed[] = {
	{"perf-storage", "Run I/O benchmarks against NVMe devices"},
	{"perf-buf", "Run benchmarks of memory registration with a device"},
	{"perf-xfer", "Run data transfer benchmarks between memories"},
	{"perf-mediate", "Compare NVMe reads submitted by clients with reads a server mediates"},
};

static const struct cli_listed g_cli_served[] = {
	{"homi", "Share NVMe controllers between processes"},
	{"qublk", "Serve an xNVMe device as a Linux block device"},
};

static const char *
cli_exec_path(void)
{
	const char *env = getenv("XNVME_EXEC_PATH");

	return (env && env[0]) ? env : XNVME_LIBEXECDIR;
}

static const char *
cli_extension_dir(void)
{
	const char *env = getenv("XNVME_EXTENSION_DIR");

	return (env && env[0]) ? env : XNVME_EXTENSIONDIR;
}

static int
cli_resolve(const char *prefix, const char *name, char *path, size_t path_len)
{
	const char *seg = cli_exec_path();
	char prog[256];

	snprintf(prog, sizeof(prog), "%s%s", prefix, name);
	for (char *c = prog; *c; ++c) {
		*c = (*c == '_') ? '-' : *c;
	}

	while (*seg) {
		const char *end = strchr(seg, CLI_PATH_SEP);
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		struct stat st;

		if (seg_len) {
			snprintf(path, path_len, "%.*s/%s%s", seg_len, seg, prog, CLI_EXE_SUFFIX);
			if (!stat(path, &st) && S_ISREG(st.st_mode)) {
				return 0;
			}
		}
		if (!end) {
			break;
		}
		seg = end + 1;
	}

	return -ENOENT;
}

#ifdef XNVME_PLATFORM_WINDOWS_ENABLED
static int
cli_untrusted(const char *path, char *why, size_t why_len)
{
	// Windows has neither the owner nor the mode bits that the check reads
	(void)path;
	(void)why;
	(void)why_len;

	return 0;
}
#else
/**
 * Whether 'id' is root, 'self', or, when xnvme runs as root, the id that sudo puts in the
 * variable 'sudo_var' for the user who ran it; git trusts the owner of a repository the same way
 */
static bool
cli_trusted_id(unsigned long id, unsigned long self, const char *sudo_var)
{
	const char *env = geteuid() ? NULL : getenv(sudo_var);
	unsigned long sudo_id;
	char *end;

	if (!id || id == self) {
		return true;
	}
	if (!env || !env[0]) {
		return false;
	}
	errno = 0;
	sudo_id = strtoul(env, &end, 10);

	return !errno && !*end && id == sudo_id;
}

static int
cli_untrusted_path(const char *path, char *why, size_t why_len)
{
	struct stat st;

	if (stat(path, &st)) {
		int err = errno;

		snprintf(why, why_len, "cannot stat '%s': %s", path, strerror(err));
		return -err;
	}
	if (!cli_trusted_id(st.st_uid, geteuid(), "SUDO_UID")) {
		snprintf(why, why_len,
			 "'%s' is owned by uid %lu, neither root nor the user running xnvme", path,
			 (unsigned long)st.st_uid);
		return -EPERM;
	}
	if (st.st_mode & S_IWOTH) {
		snprintf(why, why_len, "'%s' is writable by every user", path);
		return -EPERM;
	}
	if ((st.st_mode & S_IWGRP) && !cli_trusted_id(st.st_gid, getegid(), "SUDO_GID")) {
		snprintf(why, why_len, "'%s' is writable by the group %lu", path,
			 (unsigned long)st.st_gid);
		return -EPERM;
	}

	return 0;
}

static void
cli_dirname(const char *path, char *dir, size_t dir_len)
{
	const char *slash = strrchr(path, '/');

	if (!slash) {
		snprintf(dir, dir_len, ".");
		return;
	}
	snprintf(dir, dir_len, "%.*s", slash == path ? 1 : (int)(slash - path), path);
}

/**
 * xnvme often runs as root, so it runs a program, or reads a '<name>.extension', only when the
 * file and its directory, as named and as resolved, belong to root or the user running xnvme, and
 * only they and their groups can write them, so a build tree made under umask 002 still runs
 *
 * @return 0 when 'path' passes, otherwise a negative errno, and why in 'why'
 */
static int
cli_untrusted(const char *path, char *why, size_t why_len)
{
	char real[PATH_MAX];
	char dirs[2][PATH_MAX];
	const char *checked[3] = {dirs[0], real, dirs[1]};

	if (!realpath(path, real)) {
		int err = errno;

		snprintf(why, why_len, "cannot resolve '%s': %s", path, strerror(err));
		return -err;
	}
	cli_dirname(path, dirs[0], sizeof(dirs[0]));
	cli_dirname(real, dirs[1], sizeof(dirs[1]));
	for (int i = 0; i < 3; ++i) {
		int err = cli_untrusted_path(checked[i], why, why_len);

		if (err) {
			return err;
		}
	}

	return 0;
}
#endif

static int
cli_run(const char *path, char *argv0, int argc, char **argv)
{
	char why[4096 + 256];
	char **nargv;
	int err;

	if (cli_untrusted(path, why, sizeof(why))) {
		fprintf(stderr, "xnvme: not running '%s': %s\n", path, why);
		return 1;
	}
	nargv = calloc(argc + 2, sizeof(*nargv));
	if (!nargv) {
		fprintf(stderr, "xnvme: out of memory\n");
		return 1;
	}
	nargv[0] = argv0;
	for (int i = 0; i < argc; ++i) {
		nargv[i + 1] = argv[i];
	}

#ifdef XNVME_PLATFORM_WINDOWS_ENABLED
	// Windows has no exec that replaces the process, and joins argv into one command line
	// without quoting, so the program keeps its own name rather than 'xnvme <command>'
	nargv[0] = (char *)path;
	err = (int)_spawnv(_P_WAIT, path, (const char *const *)nargv);
	if (err >= 0) {
		free(nargv);
		return err;
	}
#else
	execv(path, nargv);
#endif
	err = errno;
	fprintf(stderr, "xnvme: cannot run '%s': %s\n", path, strerror(err));
	free(nargv);

	return 1;
}

static int
cli_dispatch(const char *prefix, const char *words, const char *name, int argc, char **argv)
{
	char path[4096];
	char argv0[512];

	if (cli_resolve(prefix, name, path, sizeof(path))) {
		fprintf(stderr, "xnvme: no command '%s%s'; see 'xnvme'\n", words, name);
		return 1;
	}
	snprintf(argv0, sizeof(argv0), "xnvme %s%s", words, name);

	return cli_run(path, argv0, argc, argv);
}

static const struct xnvme_cli_sub *
cli_builtin(struct xnvme_cli *cli, const char *name)
{
	for (int i = 0; i < cli->nsubs; ++i) {
		if (!strcmp(cli->subs[i].name, name)) {
			return &cli->subs[i];
		}
	}

	return NULL;
}

static int
cli_cmp_names(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/**
 * The length of the control character at 's': 1 for a C0 control or DEL, 2 for a C1 control as
 * UTF-8 encodes it, and 0 for any other character
 */
static size_t
cli_ctrl_len(const char *s)
{
	const unsigned char *c = (const unsigned char *)s;

	if (c[0] < 0x20 || c[0] == 0x7f) {
		return 1;
	}
	if (c[0] == 0xc2 && c[1] >= 0x80 && c[1] <= 0x9f) {
		return 2;
	}

	return 0;
}

static bool
cli_has_ctrl(const char *s)
{
	for (; *s; ++s) {
		if (cli_ctrl_len(s)) {
			return true;
		}
	}

	return false;
}

/**
 * Removes the control characters from 's', so that text from an extension cannot send an escape
 * sequence to the terminal
 */
static void
cli_strip_ctrl(char *s)
{
	char *dst = s;

	while (*s) {
		size_t len = cli_ctrl_len(s);

		if (len) {
			s += len;
			continue;
		}
		*dst++ = *s++;
	}
	*dst = '\0';
}

/**
 * Lists the programs on the exec path whose names start with 'prefix', without it; a name with a
 * control character is left out, as cli_strip_ctrl() describes
 */
static int
cli_names(const char *prefix, char **names, int names_max)
{
	const char *seg = cli_exec_path();
	size_t prefix_len = strlen(prefix);
	size_t suffix_len = strlen(CLI_EXE_SUFFIX);
	int count = 0;

	while (*seg) {
		const char *end = strchr(seg, CLI_PATH_SEP);
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		char dpath[4096];
		struct dirent *ent;
		DIR *dir;

		snprintf(dpath, sizeof(dpath), "%.*s", seg_len, seg);
		dir = seg_len ? opendir(dpath) : NULL;
		while (dir && (ent = readdir(dir)) && count < names_max) {
			size_t len = strlen(ent->d_name);
			char fpath[4096 + 256];
			struct stat st;

			if (len <= prefix_len + suffix_len ||
			    strncmp(ent->d_name, prefix, prefix_len) ||
			    cli_has_ctrl(ent->d_name)) {
				continue;
			}
			if (suffix_len && strcmp(ent->d_name + len - suffix_len, CLI_EXE_SUFFIX)) {
				continue;
			}
			if (snprintf(fpath, sizeof(fpath), "%s/%s", dpath, ent->d_name) >=
				    (int)sizeof(fpath) ||
			    stat(fpath, &st) || !S_ISREG(st.st_mode)) {
				continue;
			}
			len -= prefix_len + suffix_len;
			names[count] = malloc(len + 1);
			if (names[count]) {
				memcpy(names[count], ent->d_name + prefix_len, len);
				names[count][len] = '\0';
				count += 1;
			}
		}
		if (dir) {
			closedir(dir);
		}
		if (!end) {
			break;
		}
		seg = end + 1;
	}

	qsort(names, count, sizeof(*names), cli_cmp_names);
	for (int i = 1; i < count; ++i) {
		if (!strcmp(names[i - 1], names[i])) {
			free(names[i]);
			memmove(&names[i], &names[i + 1], (count - i - 1) * sizeof(*names));
			count -= 1;
			i -= 1;
		}
	}

	return count;
}

static void
cli_names_free(char **names, int count)
{
	for (int i = 0; i < count; ++i) {
		free(names[i]);
	}
}

#if defined(XNVME_PLATFORM_LINUX_ENABLED) || defined(XNVME_PLATFORM_FREEBSD_ENABLED)
/**
 * The result is one of four static buffers in turn, so at most four can be in use at once
 */
static const char *
cli_yq(const char *s)
{
	static char bufs[4][1024];
	static int next;
	char *buf = bufs[next++ % 4];
	size_t len = 0;

	for (; s && *s && len < sizeof(bufs[0]) - 2; ++s) {
		buf[len++] = *s;
		if (*s == '\'') {
			buf[len++] = '\'';
		}
	}
	buf[len] = '\0';

	return buf;
}
#endif

static void
cli_row(const char *cmd, const char *descr)
{
	printf("  %-24s %s\n", cmd, descr);
}

static int
cli_listed_pr(const char *heading, const struct cli_listed *listed, size_t nlisted)
{
	char path[4096];
	int nrows = 0;

	for (size_t i = 0; i < nlisted; ++i) {
		char cmd[64];

		if (cli_resolve(CLI_PROG_PREFIX, listed[i].name, path, sizeof(path))) {
			continue;
		}
		if (!nrows++ && heading) {
			printf("%s\n", heading);
		}
		snprintf(cmd, sizeof(cmd), "xnvme %s", listed[i].name);
		cli_row(cmd, listed[i].descr);
	}

	return nrows;
}

static bool
cli_is_fe_builtin(const char *name);

static bool
cli_is_listed(const char *name, const struct cli_listed *listed, size_t nlisted)
{
	for (size_t i = 0; i < nlisted; ++i) {
		if (!strcmp(listed[i].name, name)) {
			return true;
		}
	}

	return false;
}

/**
 * Copies at most 'dst_len' - 1 bytes of 'src' and terminates 'dst'
 */
static void
cli_strlcpy(char *dst, const char *src, size_t dst_len)
{
	size_t len = strnlen(src, dst_len - 1);

	memcpy(dst, src, len);
	dst[len] = '\0';
}

/**
 * Reads the section and the description of an extension from '<name>.extension' in
 * cli_extension_dir(), lines of 'section=<section>' and 'description=<text>'; other lines, such
 * as comments starting with '#', are skipped. A file that cli_untrusted() rejects is not read.
 *
 * @return 0 when the file names a section, -ENOENT otherwise
 */
static int
cli_extension_read(const char *name, char *section, size_t section_len, char *descr,
		   size_t descr_len)
{
	char why[4096 + 256];
	char path[4096];
	char line[512];
	FILE *fp;

	if (snprintf(path, sizeof(path), "%s/%s%s", cli_extension_dir(), name,
		     CLI_EXTENSION_SUFFIX) >= (int)sizeof(path)) {
		return -ENOENT;
	}

	fp = fopen(path, "r");
	if (!fp) {
		return -ENOENT;
	}
	if (cli_untrusted(path, why, sizeof(why))) {
		fprintf(stderr, "xnvme: not reading '%s': %s\n", path, why);
		fclose(fp);
		return -ENOENT;
	}
	section[0] = '\0';
	descr[0] = '\0';
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "section=", 8)) {
			cli_strlcpy(section, line + 8, section_len);
		} else if (!strncmp(line, "description=", 12)) {
			cli_strlcpy(descr, line + 12, descr_len);
		}
	}
	fclose(fp);
	cli_strip_ctrl(descr);

	return section[0] ? 0 : -ENOENT;
}

/**
 * Lists the programs on the exec path that xNVMe does not install and whose '<name>.extension'
 * names 'section', such as 'xnvme-foo' as 'xnvme foo'; a name xnvme handles itself is left
 * out, since it never runs. The heading is printed before the first row when 'nrows' is zero.
 *
 * @return 'nrows' plus the number of rows printed
 */
static int
cli_extensions_pr(struct xnvme_cli *cli, const char *section, const char *heading, int nrows)
{
	char *names[CLI_NAMES_MAX];
	int count = cli_names(CLI_PROG_PREFIX, names, CLI_NAMES_MAX);

	for (int i = 0; i < count; ++i) {
		char ext_section[32];
		char descr[256];
		char cmd[64];

		if (!strncmp(names[i], "test-", 5) || !strncmp(names[i], "example-", 8) ||
		    cli_is_fe_builtin(names[i]) || cli_builtin(cli, names[i]) ||
		    cli_is_listed(names[i], g_cli_listed,
				  sizeof g_cli_listed / sizeof(*g_cli_listed)) ||
		    cli_is_listed(names[i], g_cli_served,
				  sizeof g_cli_served / sizeof(*g_cli_served))) {
			continue;
		}
		if (cli_extension_read(names[i], ext_section, sizeof(ext_section), descr,
				       sizeof(descr)) ||
		    strcmp(ext_section, section)) {
			continue;
		}
		if (!nrows++ && heading) {
			printf("%s\n", heading);
		}
		snprintf(cmd, sizeof(cmd), "xnvme %s", names[i]);
		cli_row(cmd, descr);
	}
	cli_names_free(names, count);

	return nrows;
}

static int
cli_overview(struct xnvme_cli *cli)
{
	printf("Usage: xnvme <command> [<args>] [--help]\n");
	printf("\n");
	printf("%s\n", cli->descr_short);
	printf("\n");
	printf("Start here:\n");
#if defined(XNVME_PLATFORM_LINUX_ENABLED) || defined(XNVME_PLATFORM_FREEBSD_ENABLED)
	cli_row("xnvme list", "NVMe controller functions and their driver");
#else
	cli_row("xnvme list", "List devices on the system");
#endif
	cli_row("xnvme info <uri>", cli_builtin(cli, "info")->descr_short);
	cli_row("xnvme enum", cli_builtin(cli, "enum")->descr_short);
	cli_listed_pr(NULL, g_cli_listed, sizeof g_cli_listed / sizeof(*g_cli_listed));
	cli_extensions_pr(cli, "start", NULL, 1);
	printf("\n");
	printf("Set up the host:\n");
	cli_row("xnvme env", "Relevant system config and library introspection");
	cli_row("xnvme driver", "Bind the driver a backend needs, or show them");
	cli_extensions_pr(cli, "host", NULL, 1);
	printf("\n");
	if (cli_extensions_pr(cli, "serve", "Serve devices:",
			      cli_listed_pr("Serve devices:", g_cli_served,
					    sizeof g_cli_served / sizeof(*g_cli_served)))) {
		printf("\n");
	}
	printf("Command passthru:\n");
	cli_row("xnvme cmd-admin", "An admin command, as 'nvme admin-passthru' takes it");
	cli_row("xnvme cmd-io", "An I/O command, as 'nvme io-passthru' takes it");
	cli_row("xnvme cmd-iov", "An I/O command with its data in --vec-cnt segments");
	cli_extensions_pr(cli, "passthru", NULL, 1);
	printf("\n");
	printf("Groups, run one to list its commands:\n");
	cli_row("xnvme test", "installed test programs");
	cli_row("xnvme example", "installed example programs");

	return 0;
}

static int
cli_group_programs(const char *group, const char *prefix)
{
	char *names[CLI_NAMES_MAX];
	int count = cli_names(prefix, names, CLI_NAMES_MAX);

	if (!count) {
		printf("No %s programs found on the exec path: %s\n", group, cli_exec_path());
		return 0;
	}

	printf("The %s programs:\n", group);
	printf("\n");
	for (int i = 0; i < count; ++i) {
		printf("  xnvme %s %s\n", group, names[i]);
	}
	printf("\n");
	printf("See 'xnvme %s <name> --help' for the usage of one\n", group);
	cli_names_free(names, count);

	return 0;
}

#ifdef XNVME_PLATFORM_LINUX_ENABLED
#include <sys/resource.h>
#include <sys/utsname.h>

static bool
cli_path_exists(const char *path)
{
	struct stat st;

	return !stat(path, &st);
}

static int
cli_dir_count(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *ent;
	int count = 0;

	while (dir && (ent = readdir(dir))) {
		count += ent->d_name[0] != '.';
	}
	if (dir) {
		closedir(dir);
	}

	return dir ? count : -1;
}

static bool
cli_file_has(const char *path, const char *needle)
{
	FILE *fp = fopen(path, "r");
	char line[4096];
	bool found = false;

	while (fp && !found && fgets(line, sizeof(line), fp)) {
		found = strstr(line, needle) != NULL;
	}
	if (fp) {
		fclose(fp);
	}

	return found;
}

static long
cli_file_long(const char *path)
{
	FILE *fp = fopen(path, "r");
	long val = -1;

	if (fp) {
		if (fscanf(fp, "%ld", &val) != 1) {
			val = -1;
		}
		fclose(fp);
	}

	return val;
}

static void
cli_env_kmod(const char *name, const char *fix)
{
	struct utsname uts;
	char path[512];
	char sysname[128];
	char needle[sizeof(sysname) + 8];
	bool builtin = false, loaded, available = false;

	snprintf(sysname, sizeof(sysname), "%s", name);
	for (char *c = sysname; *c; ++c) {
		*c = (*c == '-') ? '_' : *c;
	}
	snprintf(needle, sizeof(needle), "%s ", sysname);
	loaded = false;
	{
		FILE *fp = fopen("/proc/modules", "r");
		char line[512];

		while (fp && !loaded && fgets(line, sizeof(line), fp)) {
			loaded = !strncmp(line, needle, strlen(needle));
		}
		if (fp) {
			fclose(fp);
		}
	}
	if (!uname(&uts)) {
		snprintf(needle, sizeof(needle), "/%s.ko", name);
		snprintf(path, sizeof(path), "/lib/modules/%s/modules.builtin", uts.release);
		builtin = cli_file_has(path, needle);
		snprintf(path, sizeof(path), "/lib/modules/%s/modules.dep", uts.release);
		available = builtin || loaded || cli_file_has(path, needle);
	}

	printf("  %s: {available: %s, builtin: %s, loaded: %s", name, available ? "true" : "false",
	       builtin ? "true" : "false", loaded ? "true" : "false");
	if (!builtin && !loaded) {
		printf(", fix: '%s'", cli_yq(fix));
	}
	printf("}\n");
}

static void
cli_env_node(const char *name, const char *path, const char *fix)
{
	bool exists = cli_path_exists(path);

	printf("  %s: {path: '%s', exists: %s", name, path, exists ? "true" : "false");
	if (!exists) {
		printf(", fix: '%s'", cli_yq(fix));
	}
	printf("}\n");
}

static int
cli_cmp_long(const void *a, const void *b)
{
	long x = *(const long *)a, y = *(const long *)b;

	return (x > y) - (x < y);
}

static void
cli_env_hugepages(void)
{
	DIR *dir = opendir("/sys/kernel/mm/hugepages");
	struct dirent *ent;
	long sizes[16];
	int nsizes = 0;
	long dflt = 0, reserved = 0;
	FILE *fp = fopen("/proc/meminfo", "r");
	char line[256];

	while (fp && fgets(line, sizeof(line), fp)) {
		sscanf(line, "Hugepagesize: %ld kB", &dflt);
	}
	if (fp) {
		fclose(fp);
	}
	while (dir && (ent = readdir(dir)) && nsizes < 16) {
		long kib;

		if (sscanf(ent->d_name, "hugepages-%ldkB", &kib) == 1) {
			sizes[nsizes++] = kib;
		}
	}
	if (dir) {
		closedir(dir);
	}
	qsort(sizes, nsizes, sizeof(*sizes), cli_cmp_long);

	printf("  hugepages: {default_kib: %ld, sizes: {", dflt);
	for (int i = 0; i < nsizes; ++i) {
		char path[256];
		long total, free_;
		int nnodes = 0;

		snprintf(path, sizeof(path),
			 "/sys/kernel/mm/hugepages/hugepages-%ldkB/nr_hugepages", sizes[i]);
		total = cli_file_long(path);
		snprintf(path, sizeof(path),
			 "/sys/kernel/mm/hugepages/hugepages-%ldkB/free_hugepages", sizes[i]);
		free_ = cli_file_long(path);
		reserved += total > 0 ? total : 0;
		printf("%s%ld: {total: %ld, free: %ld, nodes: {", i ? ", " : "", sizes[i], total,
		       free_);
		for (int node = 0; node < 1024; ++node) {
			long n;

			snprintf(path, sizeof(path),
				 "/sys/devices/system/node/node%d/hugepages/hugepages-%ldkB/"
				 "nr_hugepages",
				 node, sizes[i]);
			n = cli_file_long(path);
			if (n < 0) {
				if (node > 64) {
					break;
				}
				continue;
			}
			printf("%s%d: %ld", nnodes++ ? ", " : "", node, n);
		}
		printf("}}");
	}
	printf("}");
	if (!reserved) {
		printf(", fix: '%s'",
		       cli_yq("hugepages setup --count <pages>, and vm.nr_hugepages in "
			      "/etc/sysctl.d/ to keep them across a reboot"));
	}
	printf("}\n");
}

static void
cli_env_hugetlbfs(void)
{
	FILE *fp = fopen("/proc/self/mountinfo", "r");
	char line[4096];
	int count = 0;

	printf("  hugetlbfs: {paths: [");
	while (fp && fgets(line, sizeof(line), fp)) {
		char mnt[1024];

		if (!strstr(line, " - hugetlbfs ") ||
		    sscanf(line, "%*s %*s %*s %*s %1023s", mnt) != 1) {
			continue;
		}
		printf("%s'%s'", count++ ? ", " : "", cli_yq(mnt));
	}
	if (fp) {
		fclose(fp);
	}
	printf("], mounted: %s", count ? "true" : "false");
	if (!count) {
		printf(", fix: '%s'", cli_yq("hugepages mount; SPDK needs it"));
	}
	printf("}\n");
}

static void
cli_env_ctrlrs(void);

static const char *g_cli_env_tools[] = {"hugepages", "iommu"};

static bool
cli_on_path(const char *name)
{
	const char *seg = getenv("PATH");

	while (seg && *seg) {
		const char *end = strchr(seg, ':');
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		char path[4096];

		snprintf(path, sizeof(path), "%.*s/%s", seg_len, seg, name);
		if (seg_len && !access(path, X_OK)) {
			return true;
		}
		seg = end ? end + 1 : NULL;
	}

	return false;
}

static const char *g_cli_poll_hint =
	"polled I/O with io_uring needs poll queues: add \"options nvme poll_queues=4\" to "
	"/etc/modprobe.d/nvme.conf, then reload nvme or reboot; a reload drops every NVMe device "
	"on the host";

static long
cli_mod_param(const char *mod, const char *param)
{
	char path[512], line[64];
	FILE *fp;
	long val = -1;

	snprintf(path, sizeof(path), "/sys/module/%s/parameters/%s", mod, param);
	fp = fopen(path, "r");
	if (fp && fgets(line, sizeof(line), fp)) {
		val = strtol(line, NULL, 10);
	}
	if (fp) {
		fclose(fp);
	}

	return val;
}

static void
cli_env_system(void)
{
	struct utsname uts;
	struct rlimit rlim;
	bool missing = false;
	int count;

	count = cli_dir_count("/sys/kernel/iommu_groups");
	printf("  iommu: {groups: %d", count > 0 ? count : 0);
	if (count <= 0) {
		printf(", fix: '%s'",
		       cli_yq("enable VT-d or AMD-Vi in firmware; 'iommu show' prints the mode "
			      "the "
			      "kernel runs it in, and 'iommu pt' sets passthrough"));
	}
	printf("}\n");

	cli_env_kmod("vfio-pci",
		     "modprobe vfio-pci, and list it in /etc/modules-load.d/ to load at boot");
	cli_env_node("iommufd", "/dev/iommu",
		     "a kernel with CONFIG_IOMMUFD; uPCIe falls back to VFIO_TYPE1 without it");
	cli_env_node("vfio-cdev", "/dev/vfio/devices",
		     "a kernel with CONFIG_VFIO_DEVICE_CDEV; uPCIe falls back to VFIO_TYPE1 "
		     "without it");
	cli_env_kmod("uio_pci_generic",
		     "modprobe uio_pci_generic, for userspace drivers without an IOMMU");
	cli_env_hugepages();
	cli_env_hugetlbfs();

	if (!getrlimit(RLIMIT_MEMLOCK, &rlim)) {
		if (rlim.rlim_cur == RLIM_INFINITY) {
			printf("  memlock: {unlimited: true}\n");
		} else {
			printf("  memlock: {unlimited: false, limit_kib: %llu, fix: '%s'}\n",
			       (unsigned long long)rlim.rlim_cur / 1024,
			       cli_yq("ulimit -l unlimited, or a memlock entry in "
				      "/etc/security/limits.d/"));
		}
	}

	cli_env_kmod("ublk_drv", "modprobe ublk_drv; qublk needs it");
	cli_env_node("cuse", "/dev/cuse",
		     "modprobe cuse; for the NVMe ioctl mimic of homi and qublk");
	cli_env_ctrlrs();
	if (cli_mod_param("nvme", "io_queue_depth") >= 0) {
		long poll = cli_mod_param("nvme", "poll_queues");

		printf("  nvme_driver: {poll_queues: %ld, write_queues: %ld, io_queue_depth: %ld",
		       poll, cli_mod_param("nvme", "write_queues"),
		       cli_mod_param("nvme", "io_queue_depth"));
		if (!poll) {
			printf(", fix: '%s'", cli_yq(g_cli_poll_hint));
		}
		printf("}\n");
	}

	printf("  tools: {");
	for (size_t i = 0; i < sizeof g_cli_env_tools / sizeof(*g_cli_env_tools); ++i) {
		bool found = cli_on_path(g_cli_env_tools[i]);

		printf("%s%s: %s", i ? ", " : "", g_cli_env_tools[i], found ? "true" : "false");
		missing |= !found;
	}
	if (missing) {
		printf(", fix: 'pipx install hugepages iommu'");
	}
	printf("}\n");

	printf("  systemd: {running: %s}\n",
	       cli_path_exists("/run/systemd/system") ? "true" : "false");
	if (!uname(&uts)) {
		printf("  kernel: {release: '%s'}\n", cli_yq(uts.release));
	}
}
#else
static void
cli_env_system(void)
{
	printf("  platform: {checked: false, why: 'the system checks are written for Linux'}\n");
}
#endif

#define CLI_CTRLRS_MAX 256
#define CLI_DEVS_MAX 64

#if defined(XNVME_PLATFORM_LINUX_ENABLED) || defined(XNVME_PLATFORM_FREEBSD_ENABLED)
struct cli_ctrlr {
	char bdf[XNVME_IDENT_URI_LEN];
	char driver[64];
	char nsdev[XNVME_IDENT_URI_LEN];
	char iommu[8];
	char state[512];
	bool userspace;
	bool in_use; ///< In use, or its open files cannot be checked
};

struct cli_scan {
	struct cli_ctrlr *ctrlrs;
	int max;
	int count;
};

/**
 * 'nsdev' prefers a block node over a generic one; the kernel gives a namespace of a command set
 * it does not support no block node
 */
static int
cli_scan_cb(const struct xnvme_ident *ident, void *cb_args)
{
	struct cli_scan *scan = cb_args;
	struct cli_ctrlr *c;
	struct stat st, cur;

	if (ident->uri[0] != '/') {
		if (scan->count == scan->max) {
			return 1;
		}
		c = &scan->ctrlrs[scan->count++];
		memset(c, 0, sizeof(*c));
		snprintf(c->bdf, sizeof(c->bdf), "%s", ident->uri);
		snprintf(c->driver, sizeof(c->driver), "%s", ident->kernel_driver);
		snprintf(c->iommu, sizeof(c->iommu), "%s", ident->iommu_group);
		return 0;
	}
	if (!scan->count || stat(ident->uri, &st)) {
		return 0;
	}
	c = &scan->ctrlrs[scan->count - 1];
	if (!c->nsdev[0] ||
	    (S_ISBLK(st.st_mode) && !stat(c->nsdev, &cur) && !S_ISBLK(cur.st_mode))) {
		snprintf(c->nsdev, sizeof(c->nsdev), "%s", ident->uri);
	}

	return 0;
}

static int
cli_cmp_ctrlrs(const void *a, const void *b)
{
	return strcmp(((const struct cli_ctrlr *)a)->bdf, ((const struct cli_ctrlr *)b)->bdf);
}

static int
cli_scan(struct cli_ctrlr *ctrlrs, int max)
{
	struct cli_scan scan = {.ctrlrs = ctrlrs, .max = max};
	int err = xnvme_scan(NULL, NULL, cli_scan_cb, &scan);

	if (err) {
		return err;
	}
	qsort(ctrlrs, scan.count, sizeof(*ctrlrs), cli_cmp_ctrlrs);

	return scan.count;
}

static void
cli_ctrlr_state(struct cli_ctrlr *c, const char *why)
{
	snprintf(c->state, sizeof(c->state), "%s", c->in_use ? why : "");
}

static int
cli_ctrlrs(struct cli_ctrlr *ctrlrs, int max)
{
	static struct xnvme_driver_result results[CLI_CTRLRS_MAX];
	const char *bdfs[CLI_CTRLRS_MAX];
	int idx[CLI_CTRLRS_MAX];
	int count = cli_scan(ctrlrs, max < CLI_CTRLRS_MAX ? max : CLI_CTRLRS_MAX);

	for (int detach = 0; count > 0 && detach < 2; ++detach) {
		int n = 0, err;

		for (int i = 0; i < count; ++i) {
			if ((strcmp(ctrlrs[i].driver, "nvme") != 0) == (detach != 0)) {
				idx[n] = i;
				bdfs[n++] = ctrlrs[i].bdf;
			}
		}
		err = detach ? xnvme_driver_detach(bdfs, n, NULL, XNVME_DRIVER_DRY_RUN, results)
			     : xnvme_driver_attach(bdfs, n, NULL,
						   XNVME_DRIVER_DRY_RUN | XNVME_DRIVER_FORCE,
						   results);
		if (err < 0) {
			return err;
		}
		for (int j = 0; j < n; ++j) {
			struct cli_ctrlr *c = &ctrlrs[idx[j]];

			c->in_use = results[j].err == -EBUSY || results[j].err == -EACCES;
			c->userspace = detach && results[j].err != -EALREADY;
			cli_ctrlr_state(c, results[j].why);
		}
	}

	return count;
}

static void
cli_bdf(const char *arg, char *bdf, size_t len)
{
	int colons = 0;

	for (const char *c = arg; *c; ++c) {
		colons += *c == ':';
	}
	snprintf(bdf, len, "%s%s", colons == 1 ? "0000:" : "", arg);
}

static struct cli_ctrlr *
cli_ctrlr_find(struct cli_ctrlr *ctrlrs, int count, const char *bdf)
{
	for (int i = 0; i < count; ++i) {
		if (!strcmp(ctrlrs[i].bdf, bdf)) {
			return &ctrlrs[i];
		}
	}

	return NULL;
}

static int
cli_list(int argc, char **argv)
{
	static struct cli_ctrlr ctrlrs[CLI_CTRLRS_MAX];
	int count;

	if (argc) {
		printf("Usage: xnvme list\n\n");
		printf("The NVMe controller functions on the PCI bus, as YAML: the driver each "
		       "is\n");
		printf("on and its IOMMU group, read from sysfs without opening anything\n");
		return strcmp(argv[0], "--help") ? 1 : 0;
	}

	count = cli_scan(ctrlrs, CLI_CTRLRS_MAX);
	if (count < 0) {
		fprintf(stderr, "xnvme list: %s\n", strerror(-count));
		return 1;
	}
	printf("devices:%s\n", count ? "" : " {}");
	for (int i = 0; i < count; ++i) {
		char driver[80] = "null";

		if (ctrlrs[i].driver[0]) {
			snprintf(driver, sizeof(driver), "'%s'", cli_yq(ctrlrs[i].driver));
		}
		printf("  '%s': {driver: %s, iommu_group: %s}\n", cli_yq(ctrlrs[i].bdf), driver,
		       ctrlrs[i].iommu[0] ? ctrlrs[i].iommu : "null");
	}

	return 0;
}

struct cli_drv_row {
	char bdf[XNVME_IDENT_URI_LEN];
	const char *now; ///< NULL when it is no controller
	const char *from;
	const char *to;
	char note[640]; ///< "noop", "dry-run", or a reason; empty when it went
};

/**
 * The entry of 'bdf' among the functions 'xnvme driver' took off a userspace driver, as they
 * were before it, or NULL
 */
static const struct cli_ctrlr *
cli_drv_moved_find(const struct cli_ctrlr *moved, int nmoved, const char *bdf)
{
	for (int i = 0; i < nmoved; ++i) {
		if (!strcmp(moved[i].bdf, bdf)) {
			return &moved[i];
		}
	}

	return NULL;
}

/**
 * Return the function of 'row' to 'driver', the userspace driver it was on before its attach
 * was refused, and say where it is left in the note of 'row'
 */
static void
cli_drv_moved_restore(struct cli_drv_row *row, const char *driver)
{
	struct xnvme_driver_result r = {0};
	const char *bdf = row->bdf;
	size_t len = strlen(row->note);

	// It was on 'driver' already, so a signature on one of its namespaces does not refuse it
	xnvme_driver_attach(&bdf, 1, driver, XNVME_DRIVER_FORCE, &r);
	if (!r.err) {
		row->now = driver;
		snprintf(row->note + len, sizeof(row->note) - len, "; back on %s", driver);
	} else {
		snprintf(row->note + len, sizeof(row->note) - len, "; left on %s, %s", row->now,
			 r.why);
	}
}

static struct cli_drv_row *
cli_drv_row_add(struct cli_drv_row *rows, int *nrows, const char *bdf, const char *driver,
		const char *to)
{
	struct cli_drv_row *row = &rows[(*nrows)++];

	snprintf(row->bdf, sizeof(row->bdf), "%.*s", (int)sizeof(row->bdf) - 1, bdf);
	row->now = row->from = (driver && driver[0]) ? driver : "-";
	row->to = to;
	row->note[0] = '\0';

	return row;
}

static void
cli_drv_rows_pr(const struct cli_drv_row *rows, int nrows)
{
	printf("devices:%s\n", nrows ? "" : " {}");
	for (int i = 0; i < nrows; ++i) {
		const struct cli_drv_row *r = &rows[i];
		bool changed = r->now && strcmp(r->now, r->from);

		if (!r->now || !strcmp(r->now, "-")) {
			printf("  '%s': {driver: null, changed: false", cli_yq(r->bdf));
		} else {
			printf("  '%s': {driver: '%s', changed: %s", cli_yq(r->bdf),
			       cli_yq(r->now), changed ? "true" : "false");
		}
		if (!strcmp(r->note, "dry-run")) {
			printf(", why: 'dry-run, would go to %s'", cli_yq(r->to ? r->to : "-"));
		} else if (r->note[0] && strcmp(r->note, "noop")) {
			printf(", why: '%s'", cli_yq(r->note));
		}
		printf("}\n");
	}
}

static int
cli_driver_attach(int argc, char **argv, const char *driver, const struct cli_ctrlr *moved,
		  int nmoved)
{
	static struct cli_ctrlr ctrlrs[CLI_CTRLRS_MAX];
	static struct xnvme_driver_result results[CLI_CTRLRS_MAX];
	static struct cli_drv_row rows[2 * CLI_CTRLRS_MAX];
	struct cli_ctrlr *targets[CLI_CTRLRS_MAX];
	int trow[CLI_CTRLRS_MAX];
	const char *bdfs[CLI_CTRLRS_MAX];
	bool force = false, all = false, dry_run = false;
	int count, ntargets = 0, nrefused = 0, nrows = 0, err;

	count = cli_ctrlrs(ctrlrs, CLI_CTRLRS_MAX);
	for (int i = 0; i < argc; ++i) {
		char bdf[32];

		if (!strcmp(argv[i], "--force")) {
			force = true;
		} else if (!strcmp(argv[i], "--all")) {
			all = true;
		} else if (!strcmp(argv[i], "--dry-run")) {
			dry_run = true;
		} else {
			struct cli_ctrlr *c;

			cli_bdf(argv[i], bdf, sizeof(bdf));
			c = count < 0 ? NULL : cli_ctrlr_find(ctrlrs, count, bdf);
			if (!c && count >= 0) {
				struct cli_drv_row *row =
					cli_drv_row_add(rows, &nrows, bdf, "", NULL);

				row->now = NULL;
				snprintf(row->note, sizeof(row->note),
					 "not an NVMe controller function");
				nrefused += 1;
				continue;
			}
			if (c) {
				bool again = false;

				for (int j = 0; j < ntargets; ++j) {
					again |= targets[j] == c;
				}
				if (again) {
					continue;
				}
				cli_drv_row_add(rows, &nrows, c->bdf, c->driver, NULL);
				trow[ntargets] = nrows - 1;
			}
			targets[ntargets++] = c;
		}
	}
	if (count < 0) {
		fprintf(stderr, "xnvme driver: %s\n",
			count == -ENOSYS ? "not supported on this platform" : strerror(-count));
		return 1;
	}
	for (int i = 0; all && i < count; ++i) {
		struct cli_ctrlr *c = &ctrlrs[i];
		struct cli_drv_row *row;
		bool named = false;

		for (int j = 0; j < ntargets; ++j) {
			named |= targets[j] == c;
		}
		if (named) {
			continue;
		}
		row = cli_drv_row_add(rows, &nrows, c->bdf, c->driver, driver);
		if (!strcmp(c->driver, "nvme") && !c->in_use) {
			trow[ntargets] = nrows - 1;
			targets[ntargets++] = c;
		} else if (c->userspace) {
			row->to = row->from;
			snprintf(row->note, sizeof(row->note), "noop");
		} else {
			snprintf(row->note, sizeof(row->note), "skipped, %s",
				 c->in_use ? c->state : "on another driver");
		}
	}
	for (int i = 0; i < nrows; ++i) {
		const struct cli_ctrlr *m = cli_drv_moved_find(moved, nmoved, rows[i].bdf);

		if (m) {
			rows[i].from = m->driver;
		}
	}
	if (!ntargets) {
		if (!nrows && !all) {
			fprintf(stderr, "xnvme driver: name the controllers; see 'xnvme list'\n");
			return 1;
		}
		cli_drv_rows_pr(rows, nrows);
		return nrefused ? 1 : 0;
	}
	if (!dry_run && geteuid()) {
		fprintf(stderr, "xnvme driver: needs root, it rebinds drivers\n");
		return 1;
	}

	for (int i = 0; i < ntargets; ++i) {
		bdfs[i] = targets[i]->bdf;
	}
	err = xnvme_driver_attach(
		bdfs, ntargets, driver,
		(force ? XNVME_DRIVER_FORCE : 0) | (dry_run ? XNVME_DRIVER_DRY_RUN : 0), results);
	if (err < 0) {
		fprintf(stderr, "xnvme driver: %s\n", strerror(-err));
		return 1;
	}

	for (int i = 0; i < ntargets; ++i) {
		struct cli_ctrlr *c = targets[i];
		struct xnvme_driver_result *r = &results[i];
		struct cli_drv_row *row = &rows[trow[i]];

		row->to = driver;
		switch (r->err) {
		case 0:
			if (dry_run) {
				snprintf(row->note, sizeof(row->note), "dry-run");
				break;
			}
			row->now = driver;
			break;
		case -EALREADY:
			row->to = row->from;
			snprintf(row->note, sizeof(row->note), "noop");
			break;
		case -EISCONN:
			if (dry_run) {
				snprintf(row->note, sizeof(row->note), "dry-run");
				break;
			}
			snprintf(row->note, sizeof(row->note), "refused, on %s", c->driver);
			nrefused += 1;
			break;
		case -EEXIST:
			snprintf(row->note, sizeof(row->note),
				 "refused, %s; --force attaches it anyway", r->why);
			nrefused += 1;
			break;
		default:
			snprintf(row->note, sizeof(row->note), "refused, %s", r->why);
			nrefused += 1;
		}
		if (!dry_run && r->err && r->err != -EALREADY) {
			const struct cli_ctrlr *m = cli_drv_moved_find(moved, nmoved, c->bdf);

			if (m) {
				cli_drv_moved_restore(row, m->driver);
			}
		}
	}
	cli_drv_rows_pr(rows, nrows);

	return nrefused ? 1 : 0;
}

static int
cli_driver_detach(int argc, char **argv)
{
	static struct cli_ctrlr ctrlrs[CLI_CTRLRS_MAX];
	static struct cli_drv_row rows[2 * CLI_CTRLRS_MAX];
	struct cli_ctrlr *targets[CLI_CTRLRS_MAX];
	int trow[CLI_CTRLRS_MAX];
	bool all = false, dry_run = false, pick;
	int count, ntargets = 0, nrefused = 0, nrows = 0;

	count = cli_ctrlrs(ctrlrs, CLI_CTRLRS_MAX);
	for (int i = 0; i < argc; ++i) {
		char bdf[32];

		if (!strcmp(argv[i], "--all")) {
			all = true;
		} else if (!strcmp(argv[i], "--force")) {
			continue;
		} else if (!strcmp(argv[i], "--dry-run")) {
			dry_run = true;
		} else {
			struct cli_ctrlr *c;

			cli_bdf(argv[i], bdf, sizeof(bdf));
			c = count < 0 ? NULL : cli_ctrlr_find(ctrlrs, count, bdf);
			if (!c && count >= 0) {
				struct cli_drv_row *row =
					cli_drv_row_add(rows, &nrows, bdf, "", NULL);

				row->now = NULL;
				snprintf(row->note, sizeof(row->note),
					 "not an NVMe controller function");
				nrefused += 1;
				continue;
			}
			if (c) {
				cli_drv_row_add(rows, &nrows, c->bdf, c->driver, "nvme");
				trow[ntargets] = nrows - 1;
			}
			targets[ntargets++] = c;
		}
	}
	if (count < 0) {
		fprintf(stderr, "xnvme driver: %s\n",
			count == -ENOSYS ? "not supported on this platform" : strerror(-count));
		return 1;
	}
	pick = all && !ntargets && !nrefused;
	for (int i = 0; pick && i < count; ++i) {
		struct cli_ctrlr *c = &ctrlrs[i];
		struct cli_drv_row *row = cli_drv_row_add(rows, &nrows, c->bdf, c->driver, "nvme");

		if (c->userspace) {
			trow[ntargets] = nrows - 1;
			targets[ntargets++] = c;
		} else if (!strcmp(c->driver, "nvme")) {
			row->to = row->from;
			snprintf(row->note, sizeof(row->note), "noop");
		} else {
			snprintf(row->note, sizeof(row->note), "skipped, on another driver");
		}
	}
	if (!ntargets) {
		if (!nrows && !all) {
			fprintf(stderr, "xnvme driver: name the controllers; see 'xnvme list'\n");
			return 1;
		}
		cli_drv_rows_pr(rows, nrows);
		return nrefused ? 1 : 0;
	}
	if (!dry_run && geteuid()) {
		fprintf(stderr, "xnvme driver: needs root, it rebinds drivers\n");
		return 1;
	}

	for (int i = 0; i < ntargets; ++i) {
		struct cli_ctrlr *c = targets[i];
		struct cli_drv_row *row = &rows[trow[i]];
		const char *bdf = c->bdf;
		struct xnvme_driver_result r;
		int err;

		err = xnvme_driver_detach(&bdf, 1, row->to, dry_run ? XNVME_DRIVER_DRY_RUN : 0,
					  &r);
		if (err < 0) {
			snprintf(row->note, sizeof(row->note), "refused, %s", strerror(-err));
			nrefused += 1;
			continue;
		}
		if (r.err == -EALREADY) {
			row->to = row->from;
			snprintf(row->note, sizeof(row->note), "noop");
			continue;
		}
		if (r.err) {
			snprintf(row->note, sizeof(row->note), "refused, %s", r.why);
			nrefused += 1;
			continue;
		}
		if (dry_run) {
			snprintf(row->note, sizeof(row->note), "dry-run");
			continue;
		}
		row->now = row->to;
	}
	cli_drv_rows_pr(rows, nrows);

	return nrefused ? 1 : 0;
}

static int
cli_env(struct xnvme_cli *cli, int argc, char **argv);

static int
cli_driver(struct xnvme_cli *cli, int argc, char **argv)
{
	static struct cli_ctrlr moved[CLI_CTRLRS_MAX];
	char *rest[CLI_CTRLRS_MAX + 8];
	const char *be = NULL, *driver;
	int nrest = 0, nmoved = 0, err;

	for (int i = 0; i < argc; ++i) {
		if (!strcmp(argv[i], "--be") && i + 1 < argc) {
			be = argv[++i];
		} else if (!strcmp(argv[i], "--all") || !strcmp(argv[i], "--force") ||
			   !strcmp(argv[i], "--dry-run") || argv[i][0] != '-') {
			if (nrest < (int)(sizeof rest / sizeof(*rest))) {
				rest[nrest++] = argv[i];
			}
		} else {
			printf("Usage: xnvme driver [--be <backend>] [<bdf>... | --all] [--force] "
			       "[--dry-run]\n\n");
			printf("Without --be, print 'xnvme list' and 'xnvme env': each function "
			       "with "
			       "its\n");
			printf("driver, and the host setup the drivers depend on.\n\n");
			printf("With --be, put each named function, or with --all every function "
			       "not in use,\n");
			printf("on the driver the backend needs: the kernel nvme driver for the "
			       "kernel\n");
			printf("backends, a userspace driver for spdk, libvfn and upcie. A "
			       "function "
			       "whose\n");
			printf("namespaces are in use is refused; --force overrides only the "
			       "refusal "
			       "of a\n");
			printf("namespace carrying a filesystem or partition table. --dry-run "
			       "changes nothing.\n");
			return strcmp(argv[i], "--help") ? 1 : 0;
		}
	}

	if (!be) {
		if (nrest) {
			fprintf(stderr, "xnvme driver: name the backend with --be\n");
			return 1;
		}
		cli_list(0, NULL);
		printf("\n");
		return cli_env(cli, 0, NULL);
	}

	driver = xnvme_driver_for_be(be);
	if (!driver) {
		fprintf(stderr, "xnvme driver: %s\n",
			errno == ENOENT   ? "no such backend; 'xnvme env library' lists them"
			: errno == EINVAL ? "the backend uses no NVMe controller function"
			: errno == ENOSYS ? "not supported on this platform"
					  : strerror(errno));
		return 1;
	}

	if (!strcmp(driver, "nvme")) {
		err = cli_driver_detach(nrest, rest);
#ifdef XNVME_PLATFORM_LINUX_ENABLED
		if (!strncmp(be, "io_uring", strlen("io_uring")) &&
		    cli_mod_param("nvme", "poll_queues") == 0) {
			printf("hint: '%s'\n", cli_yq(g_cli_poll_hint));
		}
#endif
		return err;
	}

	// A function on another userspace driver goes to nvme on its way to 'driver', and back
	// when 'driver' refuses it
	{
		static struct cli_ctrlr ctrlrs[CLI_CTRLRS_MAX];
		int count = cli_ctrlrs(ctrlrs, CLI_CTRLRS_MAX);
		bool all = false, dry_run = false;

		for (int i = 0; i < nrest; ++i) {
			all |= !strcmp(rest[i], "--all");
			dry_run |= !strcmp(rest[i], "--dry-run");
		}
		for (int i = 0; !dry_run && i < count; ++i) {
			struct cli_ctrlr *c = &ctrlrs[i];
			struct xnvme_driver_result r;
			const char *bdf = c->bdf;
			bool named = all;

			for (int j = 0; !named && j < nrest; ++j) {
				char want[32];

				cli_bdf(rest[j], want, sizeof(want));
				named = !strcmp(want, c->bdf);
			}
			if (named && c->userspace && strcmp(c->driver, driver) &&
			    xnvme_driver_detach(&bdf, 1, NULL, 0, &r) == 0) {
				moved[nmoved++] = *c;
			}
		}
	}

	return cli_driver_attach(nrest, rest, driver, moved, nmoved);
}

#ifdef XNVME_PLATFORM_LINUX_ENABLED
static void
cli_env_ctrlrs(void)
{
	static struct cli_ctrlr ctrlrs[CLI_CTRLRS_MAX];
	const char *drivers[16];
	int counts[16] = {0};
	int ndrivers = 0;
	int count = cli_scan(ctrlrs, CLI_CTRLRS_MAX);

	for (int i = 0; i < count; ++i) {
		const char *driver = ctrlrs[i].driver[0] ? ctrlrs[i].driver : "null";
		int d;

		for (d = 0; d < ndrivers && strcmp(drivers[d], driver); ++d) {
			;
		}
		if (d == ndrivers && ndrivers < 16) {
			drivers[ndrivers++] = driver;
		}
		counts[d < 16 ? d : 15] += 1;
	}
	printf("  nvme: {controllers: %d, drivers: {", count > 0 ? count : 0);
	for (int d = 0; d < ndrivers; ++d) {
		printf("%s'%s': %d", d ? ", " : "", cli_yq(drivers[d]), counts[d]);
	}
	printf("}}\n");
}
#endif
#else
static int
cli_list(int argc, char **argv)
{
	(void)argc;
	(void)argv;

	return -1;
}

static int
cli_env(struct xnvme_cli *cli, int argc, char **argv);

static int
cli_driver(struct xnvme_cli *cli, int argc, char **argv)
{
	int err = xnvme_driver_attach(NULL, 0, NULL, 0, NULL);

	(void)argv;
	if (!argc) {
		return cli_env(cli, 0, NULL);
	}
	fprintf(stderr, "xnvme driver: %s\n",
		err == -ENOSYS ? "not supported on this platform" : strerror(-err));

	return 1;
}
#endif

static void
cli_env_library(struct xnvme_cli *cli)
{
	xnvme_ver_pr(XNVME_PR_DEF);
	printf("\nexec_path: '%s'\n", cli_exec_path());
	printf("\n");
	xnvme_libconf_pr(xnvme_libconf_get(), XNVME_PR_DEF);
	printf("\n");
	xnvme_be_attr_list_pr(XNVME_PR_DEF);
	if (cli->vcs && strcmp(cli->vcs, xnvme_ver_vcs())) {
		fprintf(stderr, "xnvme: WARNING: built from '%s', libxnvme from '%s'\n", cli->vcs,
			xnvme_ver_vcs());
	}
}

static int
cli_env(struct xnvme_cli *cli, int argc, char **argv)
{
	bool system = !argc, library = !argc;

	for (int i = 0; i < argc; ++i) {
		if (!strcmp(argv[i], "system")) {
			system = true;
		} else if (!strcmp(argv[i], "library")) {
			library = true;
		} else {
			FILE *out = strcmp(argv[i], "--help") ? stderr : stdout;

			fprintf(out, "Usage: xnvme env [system|library]\n\n");
			fprintf(out, "As YAML, what the drivers depend on, such as the IOMMU,\n");
			fprintf(out, "the kernel modules, hugepages and memlock, the NVMe\n");
			fprintf(out, "controllers and the queues of the kernel nvme driver,\n");
			fprintf(out, "each with a fix where something is missing; then the\n");
			fprintf(out, "library version, build configuration and backends.\n");
			fprintf(out, "'system' or 'library' prints one of the two.\n");
			return out == stdout ? 0 : 1;
		}
	}

	if (system) {
		printf("system:\n");
		cli_env_system();
	}
	if (library) {
		if (system) {
			printf("\n");
		}
		cli_env_library(cli);
	}

	return 0;
}

/**
 * A program on the exec path is never run under one of these names; tools/meson.build refuses one
 */
static const char *g_cli_builtins[] = {
	"env", "list", "driver", "cmd", "cmd-admin", "cmd-io", "cmd-iov", "test", "example",
};

static bool
cli_is_fe_builtin(const char *name)
{
	for (size_t i = 0; i < sizeof g_cli_builtins / sizeof(*g_cli_builtins); ++i) {
		if (!strcmp(g_cli_builtins[i], name)) {
			return true;
		}
	}

	return false;
}

static int
cli_list_cmds(struct xnvme_cli *cli, const char *group)
{
	char *names[CLI_NAMES_MAX];
	int count;

	if (!group) {
		for (size_t i = 0; i < sizeof g_cli_builtins / sizeof(*g_cli_builtins); ++i) {
			printf("%s\n", g_cli_builtins[i]);
		}
		for (int i = 0; i < cli->nsubs; ++i) {
			if (!cli_is_fe_builtin(cli->subs[i].name)) {
				printf("%s\n", cli->subs[i].name);
			}
		}
		count = cli_names(CLI_PROG_PREFIX, names, CLI_NAMES_MAX);
		for (int i = 0; i < count; ++i) {
			if (strncmp(names[i], "test-", 5) && strncmp(names[i], "example-", 8) &&
			    !cli_is_fe_builtin(names[i]) && !cli_builtin(cli, names[i])) {
				printf("%s\n", names[i]);
			}
		}
		cli_names_free(names, count);
		return 0;
	}
	if (!strcmp(group, "test") || !strcmp(group, "example")) {
		count = cli_names(strcmp(group, "test") ? CLI_EXAMPLE_PREFIX : CLI_TEST_PREFIX,
				  names, CLI_NAMES_MAX);
		for (int i = 0; i < count; ++i) {
			printf("%s\n", names[i]);
		}
		cli_names_free(names, count);
		return 0;
	}
	if (!strcmp(group, "env")) {
		printf("system\nlibrary\n");
		return 0;
	}

	fprintf(stderr, "xnvme: no group '%s'\n", group);
	return 1;
}

/**
 * @return The exit status of a command the front-end handled, or -1 for one left to
 * xnvme_cli_run()
 */
static int
cli_main(struct xnvme_cli *cli, int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : NULL;
	char path[4096];

	if (!cmd || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
		return cli_overview(cli);
	}
	if (!strcmp(cmd, "list")) {
		// cli_list() is -1 off Linux and FreeBSD; the built-in 'list' enumerates instead
		return cli_list(argc - 2, argv + 2);
	}
	if (!strcmp(cmd, "driver")) {
		return cli_driver(cli, argc - 2, argv + 2);
	}
	if (!strcmp(cmd, "cmd-admin")) {
		return cli_cmd(CLI_CMD_ADMIN, argc - 1, argv + 1);
	}
	if (!strcmp(cmd, "cmd-io")) {
		return cli_cmd(CLI_CMD_IO, argc - 1, argv + 1);
	}
	if (!strcmp(cmd, "cmd-iov")) {
		return cli_cmd(CLI_CMD_IOV, argc - 1, argv + 1);
	}
	if (cli_builtin(cli, cmd)) {
		return -1;
	}
	if (!strcmp(cmd, "env")) {
		return cli_env(cli, argc - 2, argv + 2);
	}
	if (!strcmp(cmd, "--list-cmds") || !strncmp(cmd, "--list-cmds=", 12)) {
		return cli_list_cmds(cli, cmd[11] == '=' ? cmd + 12 : NULL);
	}
	if (!strcmp(cmd, "--exec-path")) {
		printf("%s\n", cli_exec_path());
		return 0;
	}
	if (!strcmp(cmd, "cmd")) {
		printf("Commands in 'xnvme cmd':\n\n");
		cli_row("cmd-admin", "An admin command, as 'nvme admin-passthru' takes it");
		cli_row("cmd-io", "An I/O command, as 'nvme io-passthru' takes it");
		cli_row("cmd-iov", "An I/O command with its data in --vec-cnt segments");
		printf("\nSee 'xnvme <command> --help' for the description of [<args>]\n");
		return 0;
	}
	if (!strcmp(cmd, "test")) {
		return argc > 2 && strcmp(argv[2], "--help")
			       ? cli_dispatch(CLI_TEST_PREFIX, "test ", argv[2], argc - 3,
					      argv + 3)
			       : cli_group_programs("test", CLI_TEST_PREFIX);
	}
	if (!strcmp(cmd, "example")) {
		return argc > 2 && strcmp(argv[2], "--help")
			       ? cli_dispatch(CLI_EXAMPLE_PREFIX, "example ", argv[2], argc - 3,
					      argv + 3)
			       : cli_group_programs("example", CLI_EXAMPLE_PREFIX);
	}
	if (cmd[0] != '-' && !cli_resolve(CLI_PROG_PREFIX, cmd, path, sizeof(path))) {
		return cli_dispatch(CLI_PROG_PREFIX, "", cmd, argc - 2, argv + 2);
	}
	if (cmd[0] != '-') {
		fprintf(stderr, "xnvme: no command '%s'; see 'xnvme'\n", cmd);
		return 1;
	}

	return -1;
}

int
main(int argc, char **argv)
{
	int err = cli_main(&g_cli, argc, argv);

	if (err >= 0) {
		return err;
	}

	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_DEV_OPEN);
}
