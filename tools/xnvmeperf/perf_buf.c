// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#endif

#include <libxnvme.h>
#include <xnvme_util.h>
#include <xnvme_vcs.h>

#include "xnvmeperf.h"

#ifdef __linux__
#ifndef MAP_HUGE_SHIFT
#define MAP_HUGE_SHIFT 26
#endif

#define BUF_NSIZES_MAX 64

static double
usecs_since(const struct timespec *t0)
{
	struct timespec t1;

	clock_gettime(CLOCK_MONOTONIC, &t1);

	return (double)(t1.tv_sec - t0->tv_sec) * 1e6 + (double)(t1.tv_nsec - t0->tv_nsec) / 1e3;
}

static int
cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static void
pr_usecs(int indent, const char *name, double *usecs, uint32_t count)
{
	double median;

	qsort(usecs, count, sizeof(*usecs), cmp_double);
	median = (count % 2) ? usecs[count / 2] : (usecs[count / 2 - 1] + usecs[count / 2]) / 2;
	printf("%*s%s_usecs: {min: %.1f, median: %.1f, max: %.1f}\n", indent, "", name, usecs[0],
	       median, usecs[count - 1]);
}

static void
pr_times(int indent, const char *names[2], const double first[2], double *usecs[2], uint32_t count)
{
	for (int i = 0; i < 2; ++i) {
		printf("%*sfirst_%s_usecs: %.1f\n", indent, "", names[i], first[i]);
	}
	for (int i = 0; i < 2; ++i) {
		pr_usecs(indent, names[i], usecs[i], count);
	}
}

/**
 * A thread that times calls: one per CPU of --cpulist, pinned to it, or, without --cpulist, the
 * calling thread, with cpu -1
 */
struct buf_thread {
	pthread_t tid;
	int cpu;
	const int *go; ///< Set to 1 when every thread is created, to -1 when one is not
	int (*fn)(struct buf_thread *thr);
	const void *arg;  ///< What fn times, the same for every thread
	double first[2];  ///< The first of each of two calls
	double *usecs[2]; ///< The --count calls after the first, of each of two calls
	int err;
};

static void
threads_free(struct buf_thread *thrs, int nthrs)
{
	for (int i = 0; thrs && (i < nthrs); ++i) {
		free(thrs[i].usecs[0]);
		free(thrs[i].usecs[1]);
	}
	free(thrs);
}

/**
 * The threads of --cpulist, or the calling thread alone, each with room for count times of two
 * calls; merged gets room for the times of all of them
 */
static int
threads_alloc(struct xnvme_cli *cli, uint32_t count, struct buf_thread **thrs, int *nthrs,
	      double *merged[2])
{
	bool pinned = cli->given[XNVME_CLI_OPT_CPULIST];
	int n = pinned ? cli->args.ncpus : 1;

	*thrs = NULL;
	*nthrs = 0;
	if (n < 1) {
		xnvme_cli_perr("Error: --cpulist names no CPU", -EINVAL);
		return -EINVAL;
	}

	*thrs = calloc(n, sizeof(**thrs));
	merged[0] = calloc((size_t)count * n, sizeof(double));
	merged[1] = calloc((size_t)count * n, sizeof(double));
	if (!*thrs || !merged[0] || !merged[1]) {
		goto failed;
	}
	*nthrs = n;
	for (int i = 0; i < n; ++i) {
		struct buf_thread *thr = &(*thrs)[i];

		thr->cpu = pinned ? cli->args.cpus[i] : -1;
		thr->usecs[0] = calloc(count, sizeof(double));
		thr->usecs[1] = calloc(count, sizeof(double));
		if (!thr->usecs[0] || !thr->usecs[1]) {
			goto failed;
		}
	}

	return 0;

failed:
	threads_free(*thrs, *nthrs);
	*thrs = NULL;
	*nthrs = 0;
	free(merged[0]);
	free(merged[1]);
	merged[0] = merged[1] = NULL;
	xnvme_cli_perr("Error: no memory for the threads and their times", -ENOMEM);
	return -ENOMEM;
}

static void *
thread_main(void *arg)
{
	struct buf_thread *thr = arg;
	cpu_set_t cpus;
	int go;

	CPU_ZERO(&cpus);
	CPU_SET(thr->cpu, &cpus);
	thr->err = -pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);

	// spun on rather than a barrier, which a failed pthread_create() would leave waiting
	while (!(go = __atomic_load_n(thr->go, __ATOMIC_ACQUIRE))) {
		sched_yield();
	}
	if ((go > 0) && !thr->err) {
		thr->err = thr->fn(thr);
	}

	return NULL;
}

/**
 * Run fn on arg in every thread, the threads of --cpulist starting together
 *
 * @return 0 on success, the error of the first thread that failed otherwise
 */
static int
threads_run(struct buf_thread *thrs, int nthrs, int (*fn)(struct buf_thread *), const void *arg)
{
	int go = 0, n, err = 0;

	for (int i = 0; i < nthrs; ++i) {
		thrs[i].fn = fn;
		thrs[i].arg = arg;
		thrs[i].go = &go;
		thrs[i].err = 0;
	}
	if (thrs[0].cpu < 0) {
		return fn(&thrs[0]);
	}

	for (n = 0; n < nthrs; ++n) {
		err = -pthread_create(&thrs[n].tid, NULL, thread_main, &thrs[n]);
		if (err) {
			xnvme_cli_perr("pthread_create()", err);
			break;
		}
	}
	__atomic_store_n(&go, err ? -1 : 1, __ATOMIC_RELEASE);
	for (int i = 0; i < n; ++i) {
		pthread_join(thrs[i].tid, NULL);
		if (thrs[i].err && !err) {
			err = thrs[i].err;
			xnvme_cli_perr("Error: a thread of --cpulist failed", err);
		}
	}

	return err;
}

/**
 * The times of every thread together: of each call, the slowest first call of the threads, and
 * the count calls after it of every thread
 */
static void
threads_merge(const struct buf_thread *thrs, int nthrs, uint32_t count, double first[2],
	      double *merged[2])
{
	for (int c = 0; c < 2; ++c) {
		first[c] = 0;
		for (int i = 0; i < nthrs; ++i) {
			first[c] = (thrs[i].first[c] > first[c]) ? thrs[i].first[c] : first[c];
			memcpy(&merged[c][(size_t)i * count], thrs[i].usecs[c],
			       count * sizeof(double));
		}
	}
}

static int
get_count(struct xnvme_cli *cli, uint32_t *count)
{
	uint64_t given = cli->given[XNVME_CLI_OPT_COUNT] ? cli->args.count : 100;

	if (!given || (given > UINT32_MAX)) {
		xnvme_cli_perr("Error: --count must be above 0 and at most UINT32_MAX", -EINVAL);
		return -EINVAL;
	}
	*count = (uint32_t)given;

	return 0;
}

static int
parse_mib(const char *arg, size_t *nbytes, int nbytes_max)
{
	const char *pos = arg;
	int n = 0;

	if (!arg) {
		return -EINVAL;
	}
	for (;;) {
		unsigned long long mib;
		char *end;

		if ((n == nbytes_max) || (*pos < '0') || (*pos > '9')) {
			return -EINVAL;
		}
		errno = 0;
		mib = strtoull(pos, &end, 10);
		if (errno || !mib || (mib > (SIZE_MAX >> 20))) {
			return -EINVAL;
		}
		nbytes[n++] = (size_t)mib << 20;
		if (!*end) {
			return n;
		}
		if (*end != ',') {
			return -EINVAL;
		}
		pos = end + 1;
	}
}

static int
get_sizes(struct xnvme_cli *cli, size_t *nbytes)
{
	int nsizes = parse_mib(cli->args.mib, nbytes, BUF_NSIZES_MAX);

	if (nsizes < 0) {
		xnvme_cli_perr(
			"Error: --mib takes up to 64 sizes in MiB, each above 0, separated by "
			"commas",
			nsizes);
	}

	return nsizes;
}

/**
 * Register memory with dev and unregister it, timing each call: the dma-buf desc describes,
 * named by vaddr, or, when desc is NULL, the nbytes of host memory at vaddr
 */
static int
register_once(struct xnvme_dev *dev, const struct xnvme_mem_info *desc, void *vaddr, size_t nbytes,
	      double *reg_usecs, double *unreg_usecs)
{
	struct timespec t0;
	int err;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	err = desc ? xnvmeperf_register_dmabuf(dev, desc, vaddr)
		   : xnvme_buf_register(dev, vaddr, nbytes);
	*reg_usecs = usecs_since(&t0);
	if (err) {
		xnvme_cli_perr(desc ? "xnvme_buf_register_dmabuf()" : "xnvme_buf_register()", err);
		return err;
	}

	clock_gettime(CLOCK_MONOTONIC, &t0);
	err = xnvme_buf_unregister(dev, vaddr);
	*unreg_usecs = usecs_since(&t0);
	if (err) {
		xnvme_cli_perr("xnvme_buf_unregister()", err);
	}

	return err;
}

static int
register_dmabuf(struct xnvme_cli *cli, uint32_t count)
{
	static const char *names[2] = {"register", "unregister"};
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	double *usecs[2] = {NULL, NULL};
	struct xnvme_mem_info desc;
	double first[2];
	void *vaddr = MAP_FAILED;
	off_t nbytes;
	int err = 0;

	err = xnvmeperf_dmabuf_describe(cli, &desc);
	if (err) {
		return err;
	}
	nbytes = lseek(desc.dmabuf_fd, 0, SEEK_END);
	if (nbytes <= 0) {
		err = nbytes < 0 ? -errno : -EINVAL;
		xnvme_cli_perr("Error: --dmabuf-fd is no dma-buf this process holds", err);
		return err;
	}
	// addresses for the dma-buf to be named by, which nothing reads or writes
	vaddr = mmap(NULL, (size_t)nbytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
		     -1, 0);
	usecs[0] = calloc(count, sizeof(double));
	usecs[1] = calloc(count, sizeof(double));
	if ((vaddr == MAP_FAILED) || !usecs[0] || !usecs[1]) {
		err = -ENOMEM;
		xnvme_cli_perr("Error: no addresses for the dma-buf, or no memory", err);
		goto exit;
	}

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	err = err ? err : xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		goto exit;
	}

	err = register_once(dev, &desc, vaddr, 0, &first[0], &first[1]);
	if (err) {
		goto exit;
	}
	for (uint32_t i = 0; i < count; ++i) {
		err = register_once(dev, &desc, vaddr, 0, &usecs[0][i], &usecs[1][i]);
		if (err) {
			goto exit;
		}
	}

	printf("xnvme_perf_buf_register:\n");
	printf("  uri: '%s'\n", cli->args.uri);
	printf("  be: '%s'\n", cli->args.be ? cli->args.be : "");
	printf("  homi_id: %u\n", opts.homi_id);
	printf("  dmabuf_nbytes: %jd\n", (intmax_t)nbytes);
	printf("  count: %u\n", count);
	pr_times(2, names, first, usecs, count);

exit:
	xnvme_dev_close(dev);
	if (vaddr != MAP_FAILED) {
		munmap(vaddr, (size_t)nbytes);
	}
	free(usecs[1]);
	free(usecs[0]);

	return err;
}

/**
 * huge_shift 0 maps base pages: 2 MiB aligned, as SPDK registers no other memory, and without
 * transparent huge pages, which would replace them.
 */
static void *
host_map(size_t nbytes, int huge_shift)
{
	const size_t align = 2 * 1024 * 1024;
	uint8_t *raw, *vaddr;
	size_t head;

	if (huge_shift) {
		vaddr = mmap(NULL, nbytes, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
				     (huge_shift << MAP_HUGE_SHIFT),
			     -1, 0);
		return (vaddr == MAP_FAILED) ? NULL : vaddr;
	}

	raw = mmap(NULL, nbytes + align, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
		   0);
	if (raw == MAP_FAILED) {
		return NULL;
	}
	head = (align - ((uintptr_t)raw % align)) % align;
	vaddr = raw + head;
	if (head) {
		munmap(raw, head);
	}
	munmap(vaddr + nbytes, align - head);

	// a kernel without transparent huge pages fails this, and needs nothing of it
	(void)madvise(vaddr, nbytes, MADV_NOHUGEPAGE);

	return vaddr;
}

/**
 * The pages of --huge, or base pages, of which each size of --mib must be whole pages
 */
static int
get_pages(struct xnvme_cli *cli, const size_t *sizes, int nsizes, int *huge_shift,
	  size_t *page_nbytes)
{
	*huge_shift = 0;
	if (cli->args.huge) {
		*huge_shift = !strcmp(cli->args.huge, "2M")   ? 21
			      : !strcmp(cli->args.huge, "1G") ? 30
							      : 0;
		if (!*huge_shift) {
			xnvme_cli_perr("Error: --huge takes 2M or 1G", -EINVAL);
			return -EINVAL;
		}
	}
	*page_nbytes = *huge_shift ? (size_t)1 << *huge_shift : (size_t)sysconf(_SC_PAGESIZE);
	for (int i = 0; i < nsizes; ++i) {
		if (sizes[i] % *page_nbytes) {
			xnvme_cli_perr("Error: each size of --mib must be whole pages of --huge",
				       -EINVAL);
			return -EINVAL;
		}
	}

	return 0;
}

/**
 * With untouched, the memory is mapped afresh for each registration and never written; otherwise
 * it is written before the first registration, so its pages are faulted in.
 */
static int
time_host(struct xnvme_dev *dev, size_t nbytes, int huge_shift, bool untouched, uint32_t count,
	  double first[2], double *usecs[2])
{
	void *vaddr = NULL;
	int err = 0;

	for (uint32_t i = 0; i <= count; ++i) {
		double *reg = i ? &usecs[0][i - 1] : &first[0];
		double *unreg = i ? &usecs[1][i - 1] : &first[1];

		if (!vaddr) {
			vaddr = host_map(nbytes, huge_shift);
			if (!vaddr) {
				err = -errno;
				xnvme_cli_perr(
					"Error: no host memory of the pages --huge asks for; "
					"reserve hugetlb pages",
					err);
				return err;
			}
			if (!untouched) {
				memset(vaddr, 0x5a, nbytes);
			}
		}

		err = register_once(dev, NULL, vaddr, nbytes, reg, unreg);
		if (err) {
			break;
		}

		if (untouched) {
			munmap(vaddr, nbytes);
			vaddr = NULL;
		}
	}
	if (vaddr) {
		munmap(vaddr, nbytes);
	}

	return err;
}

struct host_arg {
	struct xnvme_dev *dev;
	size_t nbytes;
	int huge_shift;
	bool untouched;
	uint32_t count;
};

static int
time_host_thread(struct buf_thread *thr)
{
	const struct host_arg *a = thr->arg;

	return time_host(a->dev, a->nbytes, a->huge_shift, a->untouched, a->count, thr->first,
			 thr->usecs);
}

static int
register_host(struct xnvme_cli *cli, uint32_t count)
{
	static const char *names[2] = {"register", "unregister"};
	static const char *cases[2] = {"faulted", "untouched"};
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	struct buf_thread *thrs = NULL;
	size_t sizes[BUF_NSIZES_MAX];
	double *usecs[2] = {NULL, NULL};
	size_t page_nbytes;
	int huge_shift = 0, nsizes, nthrs = 0, err = 0;

	nsizes = get_sizes(cli, sizes);
	if (nsizes < 0) {
		return nsizes;
	}
	err = get_pages(cli, sizes, nsizes, &huge_shift, &page_nbytes);
	if (err) {
		return err;
	}

	err = threads_alloc(cli, count, &thrs, &nthrs, usecs);
	if (err) {
		return err;
	}

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	err = err ? err : xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		goto exit;
	}

	printf("xnvme_perf_buf_register:\n");
	printf("  uri: '%s'\n", cli->args.uri);
	printf("  be: '%s'\n", cli->args.be ? cli->args.be : "");
	printf("  homi_id: %u\n", opts.homi_id);
	printf("  page_nbytes: %zu\n", page_nbytes);
	printf("  count: %u\n", count);
	printf("  nthreads: %d\n", nthrs);
	printf("  sizes:\n");
	for (int i = 0; i < nsizes; ++i) {
		printf("  - nbytes: %zu\n", sizes[i]);
		for (int untouched = 0; untouched < 2; ++untouched) {
			struct host_arg arg = {dev, sizes[i], huge_shift, untouched, count};
			double first[2];

			err = threads_run(thrs, nthrs, time_host_thread, &arg);
			if (err) {
				goto exit;
			}
			threads_merge(thrs, nthrs, count, first, usecs);
			printf("    %s:\n", cases[untouched]);
			pr_times(6, names, first, usecs, count * nthrs);
		}
		fflush(stdout);
	}

exit:
	xnvme_dev_close(dev);
	threads_free(thrs, nthrs);
	free(usecs[1]);
	free(usecs[0]);

	return err;
}
#endif

#ifdef __linux__
static int
check_memory(struct xnvme_cli *cli)
{
	struct xnvme_mem_info desc;

	if (xnvmeperf_dmabuf_describe(cli, &desc)) {
		return -EINVAL;
	}
	if (!cli->given[XNVME_CLI_OPT_DMABUF_FD] == !cli->given[XNVME_CLI_OPT_MIB]) {
		xnvme_cli_perr("Error: give either --dmabuf-fd or --mib", -EINVAL);
		return -EINVAL;
	}
	if (cli->given[XNVME_CLI_OPT_HUGE] && !cli->given[XNVME_CLI_OPT_MIB]) {
		xnvme_cli_perr("Error: --huge applies to the host memory of --mib", -EINVAL);
		return -EINVAL;
	}

	return 0;
}
#endif

static int
sub_register(struct xnvme_cli *cli)
{
	uint32_t count;
	int err;

	err = get_count(cli, &count);
	if (err) {
		return err;
	}
#ifdef __linux__
	err = check_memory(cli);
	if (err) {
		return err;
	}

	if (cli->given[XNVME_CLI_OPT_DMABUF_FD] && cli->given[XNVME_CLI_OPT_CPULIST]) {
		xnvme_cli_perr("Error: --cpulist applies to the host memory of --mib", -EINVAL);
		return -EINVAL;
	}

	return cli->given[XNVME_CLI_OPT_DMABUF_FD] ? register_dmabuf(cli, count)
						   : register_host(cli, count);
#else
	err = -ENOTSUP;
	xnvme_cli_perr("Error: register maps memory with the interfaces of Linux", err);
	return err;
#endif
}

static int
sub_heap(struct xnvme_cli *cli)
{
#ifdef __linux__
	static const char *names[2] = {"open", "close"};
	const char *vfio_mode = getenv("XNVME_UPCIE_VFIO_MODE");
	struct xnvme_opts opts = {0};
	size_t sizes[BUF_NSIZES_MAX];
	double *usecs[2] = {NULL, NULL};
	uint32_t count;
	int nsizes, err;

	err = get_count(cli, &count);
	if (err) {
		return err;
	}
	nsizes = get_sizes(cli, sizes);
	if (nsizes < 0) {
		return nsizes;
	}

	usecs[0] = calloc(count, sizeof(double));
	usecs[1] = calloc(count, sizeof(double));
	if (!usecs[0] || !usecs[1]) {
		err = -ENOMEM;
		xnvme_cli_perr("Error: no memory for the times", err);
		goto exit;
	}

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	if (err) {
		xnvme_cli_perr("xnvme_cli_to_opts()", err);
		goto exit;
	}

	printf("xnvme_perf_buf_heap:\n");
	printf("  uri: '%s'\n", cli->args.uri);
	printf("  be: '%s'\n", cli->args.be ? cli->args.be : "");
	printf("  homi_id: %u\n", opts.homi_id);
	printf("  upcie_vfio_mode: '%s'\n", vfio_mode ? vfio_mode : "");
	printf("  count: %u\n", count);
	printf("  sizes:\n");
	for (int i = 0; i < nsizes; ++i) {
		double first[2];

		opts.host_heap_size = sizes[i];
		for (uint32_t j = 0; j <= count; ++j) {
			double *open_usecs = j ? &usecs[0][j - 1] : &first[0];
			double *close_usecs = j ? &usecs[1][j - 1] : &first[1];
			struct xnvme_dev *dev = NULL;
			struct timespec t0;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			err = xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
			*open_usecs = usecs_since(&t0);
			if (err) {
				xnvme_cli_perr("xnvme_dev_open_uri()", err);
				goto exit;
			}

			clock_gettime(CLOCK_MONOTONIC, &t0);
			xnvme_dev_close(dev);
			*close_usecs = usecs_since(&t0);
		}

		printf("  - host_heap_nbytes: %zu\n", sizes[i]);
		pr_times(4, names, first, usecs, count);
		fflush(stdout);
	}

exit:
	free(usecs[1]);
	free(usecs[0]);

	return err;
#else
	xnvme_cli_perr("Error: heap is implemented for Linux only", -ENOTSUP);
	return -ENOTSUP;
#endif
}

#ifdef __linux__
#define LOOKUP_BATCH 1024
#define LOOKUP_HEAP_NBYTES (2 * 1024 * 1024)

struct lookup_times {
	size_t nbytes;
	double first;
	double min;
	double median;
	double max;
};

struct lookup_arg {
	struct xnvme_dev *dev;
	uint8_t *base;
	size_t nbytes;
	size_t page_nbytes;
	uint32_t count;
};

/**
 * Time xnvme_buf_vtophys() of addresses in the nbytes at base, one per page of page_nbytes in
 * turn: one call first, then --count batches of LOOKUP_BATCH calls, as nanoseconds per call
 */
static int
time_lookups(struct buf_thread *thr)
{
	const struct lookup_arg *a = thr->arg;
	size_t npages = a->nbytes / a->page_nbytes;
	struct timespec t0;
	uint64_t phys = 0;
	int err;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	err = xnvme_buf_vtophys(a->dev, a->base, &phys);
	thr->first[0] = usecs_since(&t0) * 1e3;
	if (err) {
		xnvme_cli_perr("xnvme_buf_vtophys()", err);
		return err;
	}
	if (!phys) {
		xnvme_cli_perr("Error: xnvme_buf_vtophys() gave the address 0", -EINVAL);
		return -EINVAL;
	}

	for (uint32_t i = 0; i < a->count; ++i) {
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (uint32_t j = 0; j < LOOKUP_BATCH; ++j) {
			size_t page = ((size_t)i * LOOKUP_BATCH + j) % npages;

			err = xnvme_buf_vtophys(a->dev, a->base + page * a->page_nbytes, &phys);
			if (err) {
				xnvme_cli_perr("xnvme_buf_vtophys()", err);
				return err;
			}
		}
		thr->usecs[0][i] = usecs_since(&t0) * 1e3 / LOOKUP_BATCH;
	}

	return 0;
}

/**
 * Time the lookups of arg on every thread, and reduce the times of all of them to times
 */
static int
run_lookups(struct buf_thread *thrs, int nthrs, const struct lookup_arg *arg, double *merged[2],
	    struct lookup_times *times)
{
	uint32_t n = arg->count * (uint32_t)nthrs;
	double first[2];
	int err;

	err = threads_run(thrs, nthrs, time_lookups, arg);
	if (err) {
		return err;
	}
	threads_merge(thrs, nthrs, arg->count, first, merged);

	qsort(merged[0], n, sizeof(double), cmp_double);
	times->nbytes = arg->nbytes;
	times->first = first[0];
	times->min = merged[0][0];
	times->median = (n % 2) ? merged[0][n / 2] : (merged[0][n / 2 - 1] + merged[0][n / 2]) / 2;
	times->max = merged[0][n - 1];

	return 0;
}

static void
pr_lookups(int indent, const struct lookup_times *times)
{
	printf("%*sfirst_lookup_nsecs: %.1f\n", indent, "", times->first);
	printf("%*slookup_nsecs: {min: %.1f, median: %.1f, max: %.1f}\n", indent, "", times->min,
	       times->median, times->max);
}

/**
 * Time looking up addresses in the dma-buf of --dmabuf-fd, named by addresses reserved with
 * PROT_NONE and registered with dev
 */
static int
lookup_dmabuf(struct xnvme_cli *cli, struct xnvme_dev *dev, uint32_t count,
	      struct buf_thread *thrs, int nthrs, double *merged[2], struct lookup_times *times)
{
	struct xnvme_mem_info desc;
	off_t nbytes;
	void *vaddr;
	int err;

	err = xnvmeperf_dmabuf_describe(cli, &desc);
	if (err) {
		return err;
	}
	nbytes = lseek(desc.dmabuf_fd, 0, SEEK_END);
	if (nbytes <= 0) {
		err = nbytes < 0 ? -errno : -EINVAL;
		xnvme_cli_perr("Error: --dmabuf-fd is no dma-buf this process holds", err);
		return err;
	}
	vaddr = mmap(NULL, (size_t)nbytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
		     -1, 0);
	if (vaddr == MAP_FAILED) {
		err = -errno;
		xnvme_cli_perr("Error: no addresses for the dma-buf", err);
		return err;
	}

	err = xnvmeperf_register_dmabuf(dev, &desc, vaddr);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register_dmabuf()", err);
	} else {
		struct lookup_arg arg = {dev, vaddr, (size_t)nbytes, (size_t)sysconf(_SC_PAGESIZE),
					 count};

		err = run_lookups(thrs, nthrs, &arg, merged, times);
		xnvme_buf_unregister(dev, vaddr);
	}
	munmap(vaddr, (size_t)nbytes);

	return err;
}

/**
 * Time looking up addresses in host memory of nbytes, of the pages of huge_shift, faulted in and
 * registered with dev
 */
static int
lookup_host(struct xnvme_dev *dev, size_t nbytes, int huge_shift, size_t page_nbytes,
	    uint32_t count, struct buf_thread *thrs, int nthrs, double *merged[2],
	    struct lookup_times *times)
{
	void *vaddr = host_map(nbytes, huge_shift);
	int err;

	if (!vaddr) {
		err = -errno;
		xnvme_cli_perr("Error: no host memory of the pages --huge asks for; reserve "
			       "hugetlb pages",
			       err);
		return err;
	}
	memset(vaddr, 0x5a, nbytes);

	err = xnvme_buf_register(dev, vaddr, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
	} else {
		struct lookup_arg arg = {dev, vaddr, nbytes, page_nbytes, count};

		err = run_lookups(thrs, nthrs, &arg, merged, times);
		xnvme_buf_unregister(dev, vaddr);
	}
	munmap(vaddr, nbytes);

	return err;
}
#endif

static int
sub_lookup(struct xnvme_cli *cli)
{
#ifdef __linux__
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	struct lookup_times heap_times = {0};
	struct lookup_times times[BUF_NSIZES_MAX] = {0};
	size_t sizes[BUF_NSIZES_MAX];
	size_t page_nbytes = 0;
	struct buf_thread *thrs = NULL;
	double *merged[2] = {NULL, NULL};
	void *heap = NULL;
	int huge_shift = 0, nsizes = 0, nthrs = 0;
	uint32_t count;
	int err;

	err = get_count(cli, &count);
	err = err ? err : check_memory(cli);
	if (err) {
		return err;
	}
	if (cli->given[XNVME_CLI_OPT_MIB]) {
		nsizes = get_sizes(cli, sizes);
		if (nsizes < 0) {
			return nsizes;
		}
		err = get_pages(cli, sizes, nsizes, &huge_shift, &page_nbytes);
		if (err) {
			return err;
		}
	}

	err = threads_alloc(cli, count, &thrs, &nthrs, merged);
	if (err) {
		return err;
	}

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	err = err ? err : xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		goto exit;
	}

	heap = xnvme_buf_alloc(dev, LOOKUP_HEAP_NBYTES);
	if (!heap) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}
	{
		struct lookup_arg arg = {dev, heap, LOOKUP_HEAP_NBYTES,
					 (size_t)sysconf(_SC_PAGESIZE), count};

		err = run_lookups(thrs, nthrs, &arg, merged, &heap_times);
		if (err) {
			goto exit;
		}
	}

	// every lookup is timed before the first line of YAML, so that a runtime that prints as
	// the memory is registered does not print into the YAML
	if (cli->given[XNVME_CLI_OPT_DMABUF_FD]) {
		err = lookup_dmabuf(cli, dev, count, thrs, nthrs, merged, &times[0]);
	}
	for (int i = 0; !err && (i < nsizes); ++i) {
		err = lookup_host(dev, sizes[i], huge_shift, page_nbytes, count, thrs, nthrs,
				  merged, &times[i]);
	}
	if (err) {
		goto exit;
	}

	printf("xnvme_perf_buf_lookup:\n");
	printf("  uri: '%s'\n", cli->args.uri);
	printf("  be: '%s'\n", cli->args.be ? cli->args.be : "");
	printf("  homi_id: %u\n", opts.homi_id);
	printf("  count: %u\n", count);
	printf("  batch: %u\n", LOOKUP_BATCH);
	printf("  nthreads: %d\n", nthrs);
	printf("  heap:\n");
	printf("    nbytes: %zu\n", heap_times.nbytes);
	pr_lookups(4, &heap_times);
	if (cli->given[XNVME_CLI_OPT_DMABUF_FD]) {
		printf("  dmabuf:\n");
		printf("    nbytes: %zu\n", times[0].nbytes);
		pr_lookups(4, &times[0]);
	} else {
		printf("  page_nbytes: %zu\n", page_nbytes);
		printf("  sizes:\n");
		for (int i = 0; i < nsizes; ++i) {
			printf("  - nbytes: %zu\n", times[i].nbytes);
			pr_lookups(4, &times[i]);
		}
	}

exit:
	if (heap) {
		xnvme_buf_free(dev, heap);
	}
	xnvme_dev_close(dev);
	threads_free(thrs, nthrs);
	free(merged[1]);
	free(merged[0]);

	return err;
#else
	xnvme_cli_perr("Error: lookup maps memory with the interfaces of Linux", -ENOTSUP);
	return -ENOTSUP;
#endif
}

#ifdef __linux__
struct alloc_arg {
	struct xnvme_dev *dev;
	size_t nbytes;
	uint32_t count;
};

/**
 * Allocate a buffer and --count more, holding them all, then free them in the order they were
 * allocated, timing each call
 */
static int
time_alloc(struct buf_thread *thr)
{
	const struct alloc_arg *a = thr->arg;
	void **bufs = calloc((size_t)a->count + 1, sizeof(*bufs));
	struct timespec t0;
	uint32_t n;
	int err = 0;

	if (!bufs) {
		xnvme_cli_perr("Error: no memory for the buffer pointers", -ENOMEM);
		return -ENOMEM;
	}
	for (n = 0; n <= a->count; ++n) {
		double *usecs = n ? &thr->usecs[0][n - 1] : &thr->first[0];

		errno = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		bufs[n] = xnvme_buf_alloc(a->dev, a->nbytes);
		*usecs = usecs_since(&t0);
		if (!bufs[n]) {
			err = errno ? -errno : -ENOMEM;
			xnvme_cli_perr("xnvme_buf_alloc()", err);
			break;
		}
	}
	for (uint32_t i = 0; i < n; ++i) {
		double *usecs = i ? &thr->usecs[1][i - 1] : &thr->first[1];

		clock_gettime(CLOCK_MONOTONIC, &t0);
		xnvme_buf_free(a->dev, bufs[i]);
		*usecs = usecs_since(&t0);
	}
	free(bufs);

	return err;
}
#endif

static int
sub_alloc(struct xnvme_cli *cli)
{
#ifdef __linux__
	static const char *names[2] = {"alloc", "free"};
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	struct buf_thread *thrs = NULL;
	double *usecs[2] = {NULL, NULL};
	struct alloc_arg arg = {0};
	double first[2];
	int nthrs = 0, err;

	err = get_count(cli, &arg.count);
	if (err) {
		return err;
	}
	arg.nbytes = cli->given[XNVME_CLI_OPT_IOSIZE] ? cli->args.iosize : 4096;
	if (!arg.nbytes) {
		xnvme_cli_perr("Error: --iosize must be above 0", -EINVAL);
		return -EINVAL;
	}
	err = threads_alloc(cli, arg.count, &thrs, &nthrs, usecs);
	if (err) {
		return err;
	}

	xnvme_opts_set_defaults(&opts);
	err = xnvme_cli_to_opts(cli, &opts);
	err = err ? err : xnvme_dev_open_uri(cli->args.uri, &opts, &dev);
	if (err) {
		xnvme_cli_perr("xnvme_dev_open_uri()", err);
		goto exit;
	}
	arg.dev = dev;

	err = threads_run(thrs, nthrs, time_alloc, &arg);
	if (err) {
		goto exit;
	}
	threads_merge(thrs, nthrs, arg.count, first, usecs);

	printf("xnvme_perf_buf_alloc:\n");
	printf("  uri: '%s'\n", cli->args.uri);
	printf("  be: '%s'\n", cli->args.be ? cli->args.be : "");
	printf("  homi_id: %u\n", opts.homi_id);
	printf("  nbytes: %zu\n", arg.nbytes);
	printf("  count: %u\n", arg.count);
	printf("  nthreads: %d\n", nthrs);
	pr_times(2, names, first, usecs, arg.count * nthrs);

exit:
	xnvme_dev_close(dev);
	threads_free(thrs, nthrs);
	free(usecs[1]);
	free(usecs[0]);

	return err;
#else
	xnvme_cli_perr("Error: alloc is implemented for Linux only", -ENOTSUP);
	return -ENOTSUP;
#endif
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"register",
		"Time registering memory with a device, and unregistering it",
		"Register memory with the device and unregister it, once and then --count times, "
		"100 by default. Report the microseconds of the first registration and "
		"unregistering apart, and the minimum, median and maximum of the --count after "
		"them, so that a cost only the first call pays does not count in those. The "
		"memory is the dma-buf the process inherited as --dmabuf-fd, named by addresses "
		"reserved with PROT_NONE, which nothing reads or writes, and described by "
		"--dmabuf-kind and --dmabuf-owner; its size is the exporter's. Or it is host "
		"memory of each size of --mib, of base pages or of the "
		"hugetlb pages of --huge, timed twice: written before the first registration, so "
		"that its pages are faulted in, and untouched, mapped afresh for each "
		"registration and never written. With --cpulist, a thread pinned to each CPU it "
		"lists does the same, the threads "
		"starting together, and the report takes the times of every thread together, with "
		"the slowest first call of the threads. --cpulist applies to --mib. "
		"With --homi-id the registrations go through the server.",
		sub_register,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_DMABUF_FD, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_KIND, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_OWNER, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_MIB, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HUGE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
	{
		"heap",
		"Time opening a device with a host heap of each size, and closing it",
		"Open the device with a host heap of each size of --mib and close it, once and "
		"then --count times, 100 by default. Report the microseconds of the first open "
		"and close apart, and the minimum, median and maximum of the --count after them. "
		"The upcie backends allocate the heap of hugetlb pages, lock it and map it for "
		"the device as they open it; XNVME_UPCIE_VFIO_MODE, iommufd or type1, chooses how "
		"they map it, and is printed. Other backends have no host heap.",
		sub_heap,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_MIB, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
	{
		"lookup",
		"Time looking up the device address of registered memory",
		"Look up the device address of an address in memory with xnvme_buf_vtophys(): "
		"once, and then --count batches of 1024 lookups, 100 batches by default. Report "
		"the nanoseconds of the first lookup, and the minimum, median and maximum per "
		"lookup over the batches. The lookups go through the pages of the memory in turn: "
		"first a buffer of 2 MiB from xnvme_buf_alloc(), then the registered memory, "
		"either the dma-buf the process inherited as --dmabuf-fd, named by addresses "
		"reserved with PROT_NONE and described by --dmabuf-kind and --dmabuf-owner, or "
		"host memory of each size of --mib, of base pages or "
		"of the hugetlb pages of --huge, registered with xnvme_buf_register(). A lookup "
		"includes taking the lock of the control plane, which a command does not. "
		"With --cpulist, a thread pinned to each CPU it lists does the same, the threads "
		"starting together, and the report takes the times of every thread together, with "
		"the slowest first call of the threads. Backends "
		"that translate no addresses return -ENOSYS.",
		sub_lookup,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_DMABUF_FD, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_KIND, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_OWNER, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_MIB, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HUGE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
	{
		"alloc",
		"Time allocating buffers for I/O, and freeing them",
		"Allocate a buffer of --iosize bytes, 4096 by default, with xnvme_buf_alloc(), "
		"and then --count more, 100 by default, holding them all; then free them with "
		"xnvme_buf_free() in the order they were allocated. Report the microseconds of "
		"the first allocation and free apart, and the minimum, median and maximum of "
		"the --count after them. With --cpulist, a thread pinned to each CPU it lists "
		"does the same, the threads "
		"starting together, and the report takes the times of every thread together, with "
		"the slowest first call of the threads. With --homi-id the allocations go "
		"through the server.",
		sub_alloc,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOST_HEAP_SIZE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "xnvme perf-buf - benchmarks of memory registration with a device",
	.vcs = XNVME_VCS_TAG,
	.descr_short = "Run benchmarks of memory registration with a device",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
