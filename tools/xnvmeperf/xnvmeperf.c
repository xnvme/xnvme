#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/mman.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

#include <libxnvme.h>
#include <xnvme_util.h>
#include <xnvme_vcs.h>

#include "xnvmeperf.h"
#include "xnvmeperf_gpu.h"

struct xnvmeperf_job;
struct xnvmeperf_bref {
	struct xnvmeperf_job *job;
	uint32_t slot;
};

struct xnvmeperf_job {
	struct xnvme_dev *dev;
	struct xnvme_queue *queue;
	struct xnvme_cmd_ctx **completions; ///< Reaped from 'queue', qdepth of them; NULL with cb
	void *buf;
	void *mbuf;
	size_t mbuf_nbytes;
	uint32_t nsid;
	int opcode;
	size_t nbytes;
	uint64_t nblocks;
	uint16_t nlb;
	uint64_t offset;
	unsigned int seed;
	uint64_t io_completed;
	uint64_t io_failed;
	uint16_t failed_status;
	int queue_err; ///< Error xnvme_queue_reap() failed the queue with, 0 while intact
	uint64_t (*peek_slba)(struct xnvmeperf_job *);
	void (*advance_slba)(struct xnvmeperf_job *);
	struct xnvmeperf_args *args;
	struct xnvmeperf_gpu *gpu;
	void **bbufs;
	uint8_t *bslot_inuse;
	struct xnvmeperf_bref *brefs;
	uint32_t nslots;
	int cpu_node; ///< NUMA node of the CPU the job's thread runs on; -1 when not known
	int buf_node; ///< NUMA node of the payload, see xnvme_buf_get_props(); -1 likewise
	uint64_t buf_page_nbytes; ///< Smallest page size mapping the payload; 0 when not known
};

struct xnvmeperf_thread {
	uint16_t cpu;
	int njobs;
	int job_start;
	struct xnvmeperf_job *jobs;
	struct xnvmeperf_args *args;
	double elapsed;
	struct xnvme_dev **devs;
	int ndevs;
	int done;
	int err; ///< Set by the thread when it fails before its run; the run then fails with it
};

#ifndef XNVME_RAND_R_ENABLED
/**
 * Minimal thread-safe PRNG for platforms without rand_r() (e.g. Windows).
 *
 * Uses the glibc LCG parameters: multiplier 1103515245, increment 12345,
 * as specified in the C standard example and used by many libc implementations.
 * Returns bits [30:16] of the updated state to avoid the low-bit cycling
 * typical of LCGs, matching the behaviour of POSIX rand_r().
 *
 * @param seed  Per-caller state; must not be shared across threads
 * @return      Pseudo-random value in [0, RAND_MAX]
 */
static int
rand_r(unsigned int *seed)
{
	*seed = *seed * 1103515245 + 12345;
	return (int)((*seed >> 16) & 0x7fff);
}
#endif

/**
 * Returns the current sequential starting LBA without advancing.
 *
 * @param job  Job whose offset is read
 * @return     The next sequential starting LBA
 */
static uint64_t
peek_slba_seq(struct xnvmeperf_job *job)
{
	return job->offset;
}

/**
 * Advances the sequential cursor by nlb, wrapping at the end of the device.
 *
 * @param job  Job whose offset is advanced
 */
static void
advance_slba_seq(struct xnvmeperf_job *job)
{
	job->offset += job->nlb;
	if (job->offset >= job->nblocks * job->nlb) {
		job->offset = 0;
	}
}

/**
 * Returns a random starting LBA aligned to nlb within the device address space.
 *
 * Uses rand_r() for thread-safe random number generation seeded per-job.
 *
 * @param job  Job whose seed is used for random generation
 * @return     Random nlb-aligned starting LBA
 */
static uint64_t
peek_slba_rand(struct xnvmeperf_job *job)
{
	uint64_t slba = (rand_r(&job->seed) % job->nblocks) * job->nlb;
	return slba;
}

/**
 * No-op cursor advance for the random pattern, which holds no position.
 */
static void
advance_slba_noop(struct xnvmeperf_job *job)
{
	(void)job;
}

/**
 * Submits a single async IO using the job's slba selector and buffer.
 *
 * Advances the slba cursor only on a successful submit, so a failed submission
 * (e.g. -EBUSY) is retried on the same LBA.
 *
 * @param job  Job providing opcode, nsid, nlb, buffer, and slba selector
 * @param ctx  Command context obtained from the job's queue
 * @return     0 on success, negative errno on error
 */
static inline int
submit_io(struct xnvmeperf_job *job, struct xnvme_cmd_ctx *ctx)
{
	uint64_t slba = job->peek_slba(job);
	void *buf = job->buf;
	int slot = -1;
	int err;

	if (job->args->buf_host_bounce) {
		/* No free, drained slot: decline the submit so the caller pokes completions */
		for (uint32_t sl = 0; sl < job->nslots; sl++) {
			if (!job->bslot_inuse[sl] && xnvmeperf_gpu_bounce_ready(job->gpu, sl)) {
				slot = (int)sl;
				break;
			}
		}
		if (slot < 0) {
			return -EBUSY;
		}
		job->bslot_inuse[slot] = 1;
		buf = job->bbufs[slot];
		ctx->async.cb_arg = &job->brefs[slot];
	}

	ctx->cmd.common.cdw0 = xnvme_bits_set(
		ctx->cmd.common.cdw0, XNVME_SPEC_BASE_COMMON_COMMAND_FORMAT_CDW0_OPC, job->opcode);
	ctx->cmd.common.nsid = job->nsid;
	ctx->cmd.common.cdw12 = xnvme_bits_set(ctx->cmd.common.cdw12,
					       XNVME_SPEC_NVM_WRITE_CDW12_NLB, job->nlb - 1);
	ctx->cmd.common.cdw10 = (uint32_t)(slba);
	ctx->cmd.common.cdw11 = (uint32_t)((slba) >> 32);

	err = xnvme_cmd_pass(ctx, buf, (job->nbytes * job->nlb), job->mbuf, job->mbuf_nbytes);
	if (!err) {
		job->advance_slba(job);
	} else if (slot >= 0) {
		job->bslot_inuse[slot] = 0;
	}

	return err;
}

/**
 * Whether a failed write refused its metadata buffer rather than failed with it
 *
 * psync refuses with a vendor status of ENOTSUP; emu and thrpool complete a
 * command their sync backend refused with that errno, negated, as the status.
 */
static bool
refuses_metadata(uint16_t status)
{
	uint64_t sct = xnvme_bits_get(status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT);
	uint64_t sc = xnvme_bits_get(status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC);

	if (sct == XNVME_SPEC_BASE_STATUS_CODE_TYPE_VENDOR_SPECIFIC) {
		return sc == ENOTSUP || sc == ENOSYS;
	}

	return !sct && (sc == (uint8_t)-ENOTSUP || sc == (uint8_t)-ENOSYS);
}

/**
 * Async IO completion callback; updates job counters and returns ctx to the queue.
 *
 * @param ctx     Completed command context
 * @param cb_arg  Pointer to the xnvmeperf_job that owns the queue
 */
static void
cb_fn(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	struct xnvmeperf_job *job = cb_arg;

	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		if (!job->io_failed++) {
			job->failed_status = ctx->cpl.status;
		}
		// Not every backend clears the status when it completes a reused ctx
		memset(&ctx->cpl, 0, sizeof(ctx->cpl));
	} else {
		job->io_completed++;
	}

	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

static void
cb_fn_bounce(struct xnvme_cmd_ctx *ctx, void *cb_arg)
{
	struct xnvmeperf_bref *ref = cb_arg;
	struct xnvmeperf_job *job = ref->job;

	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		if (!job->io_failed++) {
			job->failed_status = ctx->cpl.status;
		}
		// Not every backend clears the status when it completes a reused ctx
		memset(&ctx->cpl, 0, sizeof(ctx->cpl));
	} else {
		job->io_completed++;
		xnvmeperf_gpu_bounce_copy(job->gpu, ref->slot, job->bbufs[ref->slot]);
	}

	job->bslot_inuse[ref->slot] = 0;
	xnvme_queue_put_cmd_ctx(ctx->async.queue, ctx);
}

/**
 * Accounts for a failed IO in the job's counters; the caller counts those that succeeded
 *
 * @param job  Job owning the queue the ctx was reaped from
 * @param ctx  Completed command context
 * @return     Whether the IO succeeded
 */
static inline bool
on_completion(struct xnvmeperf_job *job, struct xnvme_cmd_ctx *ctx)
{
	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		if (!job->io_failed++) {
			job->failed_status = ctx->cpl.status;
		}
		// Not every backend clears the status when it completes a reused ctx
		memset(&ctx->cpl, 0, sizeof(ctx->cpl));
		return false;
	}

	return true;
}

/**
 * Accounts for a completed IO with --buf-host-bounce; the ctx carries the bounce slot it read
 * into, which is copied to the GPU when the IO succeeded, and freed either way
 *
 * @param job  Job owning the queue the ctx was reaped from
 * @param ctx  Completed command context
 * @return     Whether the IO succeeded
 */
static inline bool
on_completion_bounce(struct xnvmeperf_job *job, struct xnvme_cmd_ctx *ctx)
{
	struct xnvmeperf_bref *ref = xnvme_cmd_ctx_get_data(ctx);
	bool succeeded = on_completion(job, ctx);

	if (succeeded) {
		xnvmeperf_gpu_bounce_copy(job->gpu, ref->slot, job->bbufs[ref->slot]);
	}
	job->bslot_inuse[ref->slot] = 0;

	return succeeded;
}

/**
 * Retrieves the IOs completed on the job's queue, accounts for each and returns their ctx
 *
 * Counts in a local: the compiler cannot see through xnvme_queue_put_cmd_ctx(), so a count kept
 * in the job would be read and written back per IO.
 *
 * -EINTR, -EAGAIN and -EBUSY of xnvme_queue_reap() leave the queue intact, so the job reaps again
 * on its next turn. Any other error is kept in 'queue_err', and the job is done with its queue.
 *
 * @param job  Job whose queue to reap
 * @return     Number of IOs reaped, negative errno when the queue failed; the IOs reaped before
 *             it failed are accounted for then as well
 */
static inline int
job_reap(struct xnvmeperf_job *job)
{
	struct xnvme_cmd_ctx **completions = job->completions;
	struct xnvme_queue *queue = job->queue;
	uint64_t completed = 0;
	uint32_t n;
	int err;

	err = xnvme_queue_reap(queue, completions, job->args->qdepth, &n);

	if (job->args->buf_host_bounce) {
		for (uint32_t i = 0; i < n; i++) {
			completed += on_completion_bounce(job, completions[i]);
			xnvme_queue_put_cmd_ctx(queue, completions[i]);
		}
	} else {
		for (uint32_t i = 0; i < n; i++) {
			completed += on_completion(job, completions[i]);
			xnvme_queue_put_cmd_ctx(queue, completions[i]);
		}
	}
	job->io_completed += completed;

	if (err && err != -EINTR && err != -EAGAIN && err != -EBUSY) {
		job->queue_err = err;
		return err;
	}

	return (int)n;
}

/**
 * Retrieves the IOs completed on the job's queue, accounts for each and submits the next IO on
 * the ctx of each that succeeded; the rest are returned to the queue
 *
 * The ctx is not returned to the free-list of the queue: returning each ctx and taking it back
 * were two calls per IO, chained through the head of that list.
 *
 * The errors of xnvme_queue_reap() are handled as in job_reap(). After an error that failed the
 * queue, every ctx is returned to the queue and no IO is submitted on it.
 *
 * @param job  Job whose queue to reap, not in --buf-host-bounce mode
 * @return     Number of IOs reaped, negative errno when the queue failed; the IOs reaped before
 *             it failed are accounted for then as well
 */
static inline int
job_reap_resubmit(struct xnvmeperf_job *job)
{
	struct xnvme_cmd_ctx **completions = job->completions;
	struct xnvme_queue *queue = job->queue;
	uint64_t completed = 0;
	bool failed;
	uint32_t n;
	int err;

	err = xnvme_queue_reap(queue, completions, job->args->qdepth, &n);
	failed = err && err != -EINTR && err != -EAGAIN && err != -EBUSY;
	for (uint32_t i = 0; i < n; i++) {
		struct xnvme_cmd_ctx *ctx = completions[i];

		if (on_completion(job, ctx)) {
			completed++;
			if (!failed && !submit_io(job, ctx)) {
				continue;
			}
		}
		xnvme_queue_put_cmd_ctx(queue, ctx);
	}
	job->io_completed += completed;

	if (failed) {
		job->queue_err = err;
		return err;
	}

	return (int)n;
}

/**
 * Delivers the IOs completed on the job's queue the way --completion selects
 *
 * @param job  Job whose queue to process
 * @return     Number of IOs delivered, negative errno on error
 */
static inline int
job_complete(struct xnvmeperf_job *job)
{
	if (job->args->completion == XNVMEPERF_COMPLETION_REAP) {
		return job_reap(job);
	}

	return xnvme_queue_poke(job->queue, 0);
}

/**
 * Delivers completions until no IO is outstanding on the job's queue
 *
 * @param job  Job whose queue to drain
 * @return     0 on success, negative errno on error
 */
static int
job_drain(struct xnvmeperf_job *job)
{
	while (xnvme_queue_get_outstanding(job->queue)) {
		int n;

		if (job->queue_err) {
			return job->queue_err;
		}

		n = job_complete(job);
		if (n < 0) {
			return n;
		}
	}

	return 0;
}

/**
 * Initializes a job for the given device and benchmark arguments.
 *
 * Derives geometry fields (nlb, nblocks, nbytes), sets the opcode and slba
 * selector based on the IO pattern, and creates the async queue. The caller
 * is responsible for allocating job->buf and calling xnvme_queue_term() on
 * cleanup.
 *
 * @param job   Job struct to initialize (must be zeroed by caller)
 * @param dev   Open xNVMe device handle
 * @param args  Benchmark arguments
 * @param seed  Initial seed for rand_r() used in random IO patterns
 * @return      0 on success, negative errno on error
 */
static int
setup_job(struct xnvmeperf_job *job, struct xnvme_dev *dev, struct xnvmeperf_args *args,
	  unsigned int seed)
{
	const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
	int err;

	job->args = args;
	job->seed = seed;
	job->dev = dev;

	job->nsid = xnvme_dev_get_nsid(job->dev);
	job->nbytes = geo->lba_nbytes;
	job->nblocks = geo->tbytes / args->iosize;
	job->nlb = args->iosize / job->nbytes;
	if (job->nlb == 0) {
		fprintf(stderr, "Error: iosize (%u) smaller than lba size (%zu)\n", args->iosize,
			job->nbytes);
		return -EINVAL;
	}

	switch (job->args->pattern) {
	case IOPATTERN_READ:
	case IOPATTERN_RANDREAD:
		job->opcode = XNVME_SPEC_NVM_READ_OPCODE;
		break;
	case IOPATTERN_WRITE:
	case IOPATTERN_RANDWRITE:
		job->opcode = XNVME_SPEC_NVM_WRITE_OPCODE;
		break;
	case IOPATTERN_VERIFY:
		// skip as opcode is set manually
		break;
	default:
		fprintf(stderr, "Error: Unsupported pattern(%d)", job->args->pattern);
		return -ENOTSUP;
	}

	switch (job->args->pattern) {
	case IOPATTERN_READ:
	case IOPATTERN_WRITE:
	case IOPATTERN_VERIFY:
		job->peek_slba = peek_slba_seq;
		job->advance_slba = advance_slba_seq;
		break;
	case IOPATTERN_RANDREAD:
	case IOPATTERN_RANDWRITE:
		job->peek_slba = peek_slba_rand;
		job->advance_slba = advance_slba_noop;
		break;
	default:
		fprintf(stderr, "Error: Unsupported pattern(%d)", job->args->pattern);
		return -ENOTSUP;
	}

	err = xnvme_queue_init(job->dev, args->qdepth, args->queue_opts, &job->queue);
	if (err == -ERANGE) {
		fprintf(stderr,
			"Error: --qdepth %u is more than one queue on %s can hold: the backend "
			"tracks at most 1024 commands in flight per queue, and the drive's "
			"CAP.MQES bounds its entries; lower --qdepth or raise --nqueues: "
			"err(%d)\n",
			args->qdepth, xnvme_dev_get_ident(job->dev)->uri, err);
		return err;
	}
	if (err) {
		xnvme_cli_perr("Failed: xnvme_queue_init()", err);
		return err;
	}

	if (args->completion == XNVMEPERF_COMPLETION_CB) {
		xnvme_queue_set_cb(job->queue, args->buf_host_bounce ? cb_fn_bounce : cb_fn, job);
		return 0;
	}

	job->completions = calloc(args->qdepth, sizeof(*job->completions));
	if (!job->completions) {
		xnvme_cli_perr("Failed: calloc() for completions", -ENOMEM);
		return -ENOMEM;
	}

	return 0;
}

static uint64_t
dmabuf_slice_nbytes(const struct xnvmeperf_args *args)
{
	return ((uint64_t)args->iosize + 4095) & ~(uint64_t)4095;
}

/* The PCI address 'bdf', in the form dddd:bb:dd.f, encoded as struct xnvme_mem_info encodes it */
static int
parse_bdf(const char *bdf, uint32_t *owner)
{
	unsigned int domain, bus, dev, fn;
	int end = 0;

	if ((strlen(bdf) != 12) || (strspn(bdf, "0123456789abcdefABCDEF:.") != 12) ||
	    (sscanf(bdf, "%4x:%2x:%2x.%1x%n", &domain, &bus, &dev, &fn, &end) != 4) ||
	    (end != 12) || (dev > 0x1f) || (fn > 7)) {
		return -EINVAL;
	}
	*owner = domain << 16 | bus << 8 | dev << 3 | fn;

	return 0;
}

int
xnvmeperf_dmabuf_describe(const struct xnvme_cli *cli, struct xnvme_mem_info *mem)
{
	const char *kind = cli->args.dmabuf_kind;
	const char *owner = cli->args.dmabuf_owner;

	*mem = (struct xnvme_mem_info){.dmabuf_fd = -1};

	if (!cli->given[XNVME_CLI_OPT_DMABUF_FD]) {
		if (cli->given[XNVME_CLI_OPT_DMABUF_KIND] ||
		    cli->given[XNVME_CLI_OPT_DMABUF_OWNER]) {
			xnvme_cli_perr(
				"Error: --dmabuf-kind and --dmabuf-owner describe --dmabuf-fd",
				-EINVAL);
			return -EINVAL;
		}
		return 0;
	}
	if (!cli->given[XNVME_CLI_OPT_DMABUF_KIND] || !kind) {
		xnvme_cli_perr("Error: --dmabuf-fd needs --dmabuf-kind 'host' or 'device'",
			       -EINVAL);
		return -EINVAL;
	}

	if (!strcmp(kind, "host")) {
		if (cli->given[XNVME_CLI_OPT_DMABUF_OWNER]) {
			xnvme_cli_perr("Error: --dmabuf-owner is for --dmabuf-kind 'device'",
				       -EINVAL);
			return -EINVAL;
		}
		mem->kind = XNVME_MEM_KIND_HOST;
	} else if (!strcmp(kind, "device")) {
		if (!cli->given[XNVME_CLI_OPT_DMABUF_OWNER] || !owner) {
			xnvme_cli_perr(
				"Error: --dmabuf-kind 'device' needs --dmabuf-owner, the PCI "
				"address of the device",
				-EINVAL);
			return -EINVAL;
		}
		if (parse_bdf(owner, &mem->owner) || !mem->owner) {
			xnvme_cli_perr("Error: --dmabuf-owner is a PCI address dddd:bb:dd.f of a "
				       "device, not 0000:00:00.0",
				       -EINVAL);
			return -EINVAL;
		}
		mem->kind = XNVME_MEM_KIND_DEVICE;
	} else {
		xnvme_cli_perr("Error: --dmabuf-kind is 'host' or 'device'", -EINVAL);
		return -EINVAL;
	}
	mem->dmabuf_fd = cli->args.dmabuf_fd;

	return 0;
}

int
xnvmeperf_register_dmabuf(struct xnvme_dev *dev, const struct xnvme_mem_info *desc, void *vaddr)
{
	struct xnvme_mem_info mem = *desc;
	off_t size = lseek(desc->dmabuf_fd, 0, SEEK_END);

	mem.va = (uintptr_t)vaddr;
	mem.nbytes = size < 0 ? 0 : (uint64_t)size;

	return xnvme_buf_register_dmabuf(dev, &mem);
}

/**
 * Allocate the payload of the job with the given index among all jobs of the run
 *
 * The job index picks the job's slice of an inherited dma-buf, so that each job has its own.
 */
static void *
io_buf_alloc(struct xnvme_dev *dev, const struct xnvmeperf_args *args, int job_idx)
{
	void *buf;
	int err;

	if (args->dmabuf_va) {
		uint64_t nslices = args->dmabuf_nbytes / dmabuf_slice_nbytes(args);
		uint64_t slice = (uint64_t)job_idx % nslices;

		// Each job registers the whole dma-buf; the library counts the registrations
		err = xnvmeperf_register_dmabuf(dev, &args->dmabuf, args->dmabuf_va);
		if (err) {
			xnvme_cli_perr("Failed: xnvme_buf_register_dmabuf()", err);
			errno = -err;
			return NULL;
		}

		return (char *)args->dmabuf_va + slice * dmabuf_slice_nbytes(args);
	}
	if (!args->gpu_buf) {
		return xnvme_buf_alloc(dev, args->iosize);
	}

	buf = xnvmeperf_gpu_buf_alloc(args->opts.gpu_id, args->iosize);
	if (!buf) {
		return NULL;
	}

	err = xnvme_buf_register(dev, buf, args->iosize);
	if (err) {
		xnvme_cli_perr("Failed: xnvme_buf_register()", err);
		xnvmeperf_gpu_buf_free(buf);
		errno = -err;
		return NULL;
	}

	return buf;
}

static void
io_buf_free(struct xnvme_dev *dev, const struct xnvmeperf_args *args, void *buf)
{
	if (args->dmabuf_va) {
		xnvme_buf_unregister(dev, args->dmabuf_va);
		return;
	}
	if (args->gpu_buf) {
		xnvme_buf_unregister(dev, buf);
		xnvmeperf_gpu_buf_free(buf);
		return;
	}

	xnvme_buf_free(dev, buf);
}

static void
thread_term(struct xnvmeperf_thread *thread)
{
	if (!thread->jobs) {
		return;
	}

	for (int i = 0; i < thread->ndevs; i++) {
		struct xnvmeperf_job *job = &thread->jobs[i];

		if (job->gpu) {
			xnvmeperf_gpu_bounce_close(job->gpu);
			job->gpu = NULL;
		}
		if (job->bbufs) {
			for (uint32_t sl = 0; sl < job->nslots; sl++) {
				if (job->bbufs[sl]) {
					xnvme_buf_free(job->dev, job->bbufs[sl]);
				}
			}
			free(job->bbufs);
		}
		free(job->bslot_inuse);
		free(job->brefs);
		if (job->buf) {
			io_buf_free(job->dev, thread->args, job->buf);
		}
		if (job->queue) {
			xnvme_queue_term(job->queue);
		}
		free(job->completions);
	}
	free(thread->jobs);
}

static int
job_bounce_init(struct xnvmeperf_job *job, struct xnvmeperf_args *args)
{
	uint32_t n = args->qdepth;

	/* 128 MiB in flight at most, so the heap stays under the GPU's IOMMU aperture */
	{
		uint64_t cap = (128UL << 20) / args->iosize;
		if (cap < 1) {
			cap = 1;
		}
		if (n > cap) {
			n = (uint32_t)cap;
		}
	}

	job->nslots = n;
	job->bbufs = calloc(n, sizeof(*job->bbufs));
	job->bslot_inuse = calloc(n, sizeof(*job->bslot_inuse));
	job->brefs = calloc(n, sizeof(*job->brefs));
	if (!job->bbufs || !job->bslot_inuse || !job->brefs) {
		return -ENOMEM;
	}

	job->gpu = xnvmeperf_gpu_bounce_open(args->opts.gpu_id, args->iosize, n);
	if (!job->gpu) {
		return -errno;
	}

	for (uint32_t sl = 0; sl < n; sl++) {
		job->brefs[sl].job = job;
		job->brefs[sl].slot = sl;
		job->bbufs[sl] = xnvme_buf_alloc(job->dev, args->iosize);
		if (!job->bbufs[sl]) {
			return -errno;
		}
		xnvmeperf_gpu_bounce_register(job->gpu, sl, job->bbufs[sl]);
	}

	return 0;
}

/**
 * The NUMA node of the CPU the calling thread runs on
 *
 * @return The node, or -1 where the platform does not say
 */
static int
cpu_numa_node(void)
{
#if defined(__linux__) && defined(SYS_getcpu)
	unsigned int cpu = 0, node = 0;

	if (!syscall(SYS_getcpu, &cpu, &node, NULL)) {
		return (int)node;
	}
#endif
	return -1;
}

/**
 * The NUMA node of the PCIe function behind a device URI, as sysfs gives it
 *
 * Takes a PCI address, such as 0000:01:00.0, or a block or generic device node of the
 * kernel's NVMe driver, such as /dev/nvme0n1 or /dev/ng0n1.
 *
 * @return The node, or -1 when the URI names no such device or the kernel does not know
 */
static int
dev_numa_node(const char *uri)
{
#ifdef __linux__
	const char *name = strrchr(uri, '/');
	char path[256];
	FILE *fp = NULL;
	int node = -1;

	if (!strncmp(uri, "/dev/", 5) && name) {
		snprintf(path, sizeof(path), "/sys/class/block/%s/device/device/numa_node",
			 name + 1);
		fp = fopen(path, "r");
		if (!fp) {
			snprintf(path, sizeof(path),
				 "/sys/class/nvme-generic/%s/device/device/numa_node", name + 1);
			fp = fopen(path, "r");
		}
	} else if (!strchr(uri, '/')) {
		snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/numa_node", uri);
		fp = fopen(path, "r");
	}
	if (fp) {
		if (fscanf(fp, "%d", &node) != 1) {
			node = -1;
		}
		fclose(fp);
	}

	return node;
#else
	(void)uri;
	return -1;
#endif
}

/**
 * Record the NUMA node of the job's CPU and payload, once the thread runs where it will
 *
 * The payload is read where the CPU has written it, so that the kernel has placed its pages.
 */
static void
job_locality(struct xnvmeperf_job *job, struct xnvmeperf_args *args)
{
	void *payload = job->buf ? job->buf : (job->bbufs ? job->bbufs[0] : NULL);
	struct xnvme_buf_props props = {0};

	job->cpu_node = cpu_numa_node();
	job->buf_node = -1;
	job->buf_page_nbytes = 0;
	if (payload && !xnvme_buf_get_props(payload, args->iosize, &props)) {
		job->buf_node = props.numa_node;
		// A range the CPU cannot access, such as a dma-buf's, maps no pages of the memory
		if (props.cpu_access != XNVME_BUF_PROP_NO) {
			job->buf_page_nbytes = props.page_nbytes;
		}
	}
}

static int
thread_init(struct xnvmeperf_thread *thread, struct xnvmeperf_args *args)
{
	int err;

	thread->njobs = thread->ndevs;
	thread->jobs = calloc(thread->ndevs, sizeof(struct xnvmeperf_job));
	if (!thread->jobs) {
		err = -errno;
		xnvme_cli_perr("Failed: calloc() for jobs", err);
		return err;
	}

	for (int i = 0; i < thread->ndevs; i++) {
		struct xnvmeperf_job *job = &thread->jobs[i];

		err = setup_job(job, thread->devs[(thread->job_start + i) / (int)args->nqueues],
				args, (unsigned int)(thread->cpu * 1000 + i));
		if (err) {
			xnvme_cli_perr("Failed: setup_job()", err);
			return err;
		}
	}

	return err;
}

/**
 * Allocate and fill the payload of each job of the thread
 *
 * Called by the thread once it is pinned, so that the pages a CPU allocator hands out are
 * first touched, and thereby placed, on the NUMA node of the thread's CPU.
 */
static int
thread_payload_init(struct xnvmeperf_thread *thread, struct xnvmeperf_args *args)
{
	int err;

	for (int i = 0; i < thread->ndevs; i++) {
		struct xnvmeperf_job *job = &thread->jobs[i];

		if (args->buf_host_bounce) {
			err = job_bounce_init(job, args);
			if (err) {
				xnvme_cli_perr("Failed: job_bounce_init()", err);
				return err;
			}
			continue;
		}

		job->buf = io_buf_alloc(job->dev, args, thread->job_start + i);
		if (!job->buf) {
			err = -errno;
			xnvme_cli_perr("Failed: IO buffer allocation", err);
			return err;
		}

		// The CPU may be unable to access a dma-buf: no fill
		if (args->dmabuf_va) {
			continue;
		}
		err = xnvme_buf_fill(job->buf, args->iosize, "anum");
		if (err) {
			xnvme_cli_perr("Failed: xnvme_buf_fill()", err);
			return err;
		}
	}

	return 0;
}

/**
 * Per-CPU benchmark thread; runs IO against the devices assigned to this thread.
 *
 * Sets up one job per device, fills queues to depth, then drives a time-bounded
 * IO loop. Elapsed time and per-job completion counters are written back into
 * the thread struct for aggregation by the main thread.
 *
 * @param arg  Pointer to xnvmeperf_thread describing this thread's assignment
 * @return     Always NULL
 */
static void *
thread_fn(void *arg)
{
	struct xnvmeperf_thread *thread = arg;
	struct xnvmeperf_args *args = thread->args;
	struct xnvme_timer timer = {0};
	uint64_t runtime_ns = (uint64_t)args->time * 1000000000ULL;
	int err;

	err = xnvme_util_pin_to_cpu(thread->cpu);
	if (err == ENOSYS) {
		fprintf(stderr, "Warning: CPU pinning not supported on this platform\n");
	} else if (err) {
		fprintf(stderr, "Warning: failed to pin thread to CPU %" PRIu16 "\n", thread->cpu);
	}

	if (args->buf_host_bounce && xnvmeperf_gpu_set_device(args->opts.gpu_id)) {
		fprintf(stderr, "Error: could not select GPU %u on this thread\n",
			args->opts.gpu_id);
		thread->err = -ENODEV;
		thread->done = 1;
		return NULL;
	}

	err = thread_payload_init(thread, args);
	if (err) {
		thread->err = err;
		thread->done = 1;
		return NULL;
	}

	for (int i = 0; i < thread->ndevs; i++) {
		job_locality(&thread->jobs[i], args);
	}

	xnvme_timer_start(&timer);

	// Fill all queues to depth
	for (int i = 0; i < thread->ndevs; i++) {
		struct xnvmeperf_job *job = &thread->jobs[i];

		for (uint32_t d = 0; d < args->qdepth; d++) {
			struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(job->queue);
			if (!ctx) {
				break;
			}

			err = submit_io(job, ctx);
			if (err) {
				xnvme_queue_put_cmd_ctx(job->queue, ctx);
				break;
			}
		}
	}

	{
		unsigned int poke_count = 0;

		while (1) {
			for (int i = 0; i < thread->ndevs; i++) {
				struct xnvmeperf_job *job = &thread->jobs[i];
				struct xnvme_cmd_ctx *ctx;
				int n;

				if (job->queue_err) {
					continue;
				}

				if (args->completion == XNVMEPERF_COMPLETION_REAP &&
				    !args->buf_host_bounce) {
					n = job_reap_resubmit(job);
				} else {
					n = job_complete(job);
				}
				if (n < 0 && job->queue_err) {
					continue;
				}

				while ((ctx = xnvme_queue_get_cmd_ctx(job->queue))) {
					if (submit_io(job, ctx)) {
						xnvme_queue_put_cmd_ctx(job->queue, ctx);
						break;
					}
				}
			}

			if ((++poke_count & 63) == 0) {
				int nfailed = 0;

				xnvme_timer_stop(&timer);
				if (xnvme_timer_elapsed_nsecs(&timer) >= runtime_ns) {
					break;
				}

				for (int i = 0; i < thread->ndevs; i++) {
					nfailed += thread->jobs[i].queue_err != 0;
				}
				if (nfailed == thread->ndevs) {
					break;
				}
			}
		}
	}

	for (int i = 0; i < thread->ndevs; i++) {
		job_drain(&thread->jobs[i]);
		if (args->buf_host_bounce) {
			xnvmeperf_gpu_bounce_drain(thread->jobs[i].gpu);
		}
	}

	xnvme_timer_stop(&timer);
	thread->elapsed = xnvme_timer_elapsed_secs(&timer);
	thread->done = 1;

	return NULL;
}

static void
print_run_args(struct xnvmeperf_args *args, const char *pattern, bool hip)
{
	printf("Running xnvme perf-storage with arguments:\n");
	printf("- Devices: [");
	for (int i = 0; i < args->ndevs; i++) {
		if (i) {
			printf(", ");
		}
		printf("%s", args->dev_uris[i]);
	}
	printf("] (total: %d)\n", args->ndevs);
	printf("- io pattern: %s\n", pattern);
	printf("- queues per device: %u\n", args->nqueues);
	printf("- queue depth: %u\n", args->qdepth);
	if (hip) {
		printf("- sq in host memory: %s\n",
		       (args->queue_opts & XNVME_QUEUE_SQ_HOSTMEM) ? "yes" : "no");
	} else {
		printf("- gpu-issued batches per queue: %u\n", args->nbatches);
		printf("- cq in gpu memory: %s\n",
		       (args->queue_opts & XNVME_QUEUE_P2P_CQ_MIRROR) ? "yes" : "no");
		printf("- sq in host memory: %s\n",
		       (args->queue_opts & XNVME_QUEUE_SQ_HOSTMEM) ? "yes" : "no");
		printf("- buf host bounce (read to host, copy to GPU): %s\n",
		       args->buf_host_bounce ? "yes" : "no");
		printf("- completion: %s\n",
		       args->completion == XNVMEPERF_COMPLETION_REAP ? "reap" : "cb");
	}
	if (args->opts.homi_id) {
		printf("- served by homi: %u\n", args->opts.homi_id);
	}
	if (args->dmabuf_va) {
		printf("- payloads in dma-buf: fd %d, %zu bytes, slices of %" PRIu64 " bytes\n",
		       args->dmabuf.dmabuf_fd, args->dmabuf_nbytes, dmabuf_slice_nbytes(args));
	}
	printf("- io size: %u\n", args->iosize);
	printf("- runtime: %u\n", args->time);

	if (args->ncpus) {
		printf("- CPUs: [");
		for (int i = 0; i < args->ncpus; i++) {
			if (i) {
				printf(", ");
			}
			printf("%" PRIu16, args->cpus[i]);
		}
		printf("] (total: %" PRIu16 ")\n", args->ncpus);
	}
}

/**
 * Print a performance results table.
 *
 * @param title    Header string (e.g. "xnvme perf-storage run" or "xnvme perf-storage cuda-run")
 * @param elapsed  Elapsed time in seconds
 * @param uris     Device URI strings
 * @param ndevs    Number of devices
 * @param iops     Per-device IOPS
 * @param mibps    Per-device throughput in MiB/s
 * @param failed   Per-device failed I/O count
 * @param cpus     Per-device CPU strings, or NULL to omit the CPUs column
 */
static void
print_perf_results(const char *title, double elapsed, const char **uris, int ndevs,
		   const double *iops, const double *mibps, const uint64_t *failed,
		   const char **cpus)
{
	double total_iops = 0, total_mibps = 0;
	uint64_t total_failed = 0;
	const char *vcs = xnvme_ver_vcs();

	printf("\n");
	printf("====================================================================\n");
	printf(" %s (v%d.%d.%d%s%s) (elapsed: %.2fs)\n", title, xnvme_ver_major(),
	       xnvme_ver_minor(), xnvme_ver_patch(), *vcs ? " - " : "", vcs, elapsed);
	printf("====================================================================\n");
	if (cpus) {
		printf(" %-20s  %6s  %12s %10s %8s\n", "Device", "CPUs", "IOPS", "MiB/s",
		       "Failed");
	} else {
		printf(" %-20s  %12s %10s %8s\n", "Device", "IOPS", "MiB/s", "Failed");
	}

	for (int d = 0; d < ndevs; d++) {
		if (cpus) {
			printf(" %-20s  %6s  %12.2f %10.2f %8lu\n", uris[d], cpus[d], iops[d],
			       mibps[d], (unsigned long)failed[d]);
		} else {
			printf(" %-20s  %12.2f %10.2f %8lu\n", uris[d], iops[d], mibps[d],
			       (unsigned long)failed[d]);
		}

		total_iops += iops[d];
		total_mibps += mibps[d];
		total_failed += failed[d];
	}

	printf("--------------------------------------------------------------------\n");
	if (cpus) {
		printf(" %-29s %12.2f %10.2f %8lu\n", "Total:", total_iops, total_mibps,
		       (unsigned long)total_failed);
	} else {
		printf(" %-21s %12.2f %10.2f %8lu\n", "Total:", total_iops, total_mibps,
		       (unsigned long)total_failed);
	}
	printf("====================================================================\n");
}

void
print_intermediate_header(void)
{
	printf("Time,IOPS,MiB/s\n");
	fflush(stdout);
}

void
print_intermediate_result(double elapsed, double interval, uint64_t completed, uint32_t iosize)
{
	double iops, mibs;

	if (interval <= 0.0) {
		return;
	}

	iops = (double)completed / interval;
	mibs = ((double)completed * (double)iosize) / (interval * 1024.0 * 1024.0);

	printf("%.2f,%.2f,%.2f\n", elapsed, iops, mibs);
	fflush(stdout);
}

static void
print_intermediate_thread_result(struct xnvmeperf_thread *threads, struct xnvmeperf_args *args,
				 double elapsed, double interval, uint64_t *prev_completed)
{
	uint64_t completed = 0;

	for (int t = 0; t < args->ncpus; t++) {
		struct xnvmeperf_thread *thread = &threads[t];

		for (int j = 0; j < thread->njobs; j++) {
			completed += thread->jobs[j].io_completed;
		}
	}

	print_intermediate_result(elapsed, interval, completed - *prev_completed, args->iosize);
	*prev_completed = completed;
}

/**
 * Print, per job, the NUMA nodes of its CPU, its device and its payload, and the page size
 *
 * A job whose CPU or payload lies on another node than its device crosses the interconnect
 * between the nodes on every I/O, which shows as lower IOPS or higher latency. A node that is
 * not known prints as '-', for example a payload in GPU memory or a device that is not a
 * PCIe function of this host.
 */
static void
print_locality(struct xnvmeperf_thread *threads, struct xnvmeperf_args *args)
{
	int nremote = 0;

	printf("\n NUMA locality\n");
	printf(" %-6s %-8s %-20s %-11s %-12s %s\n", "CPU", "CPU node", "Device", "Device node",
	       "Payload node", "Payload pages");
	for (int t = 0; t < args->ncpus; t++) {
		struct xnvmeperf_thread *thread = &threads[t];

		for (int j = 0; j < thread->njobs; j++) {
			struct xnvmeperf_job *job = &thread->jobs[j];
			const char *uri =
				args->dev_uris[(thread->job_start + j) / (int)args->nqueues];
			int dev_node = dev_numa_node(uri);
			char cpu_s[16] = "-", dev_s[16] = "-", buf_s[16] = "-", pages_s[24] = "-";

			if (job->cpu_node >= 0) {
				snprintf(cpu_s, sizeof(cpu_s), "%d", job->cpu_node);
			}
			if (dev_node >= 0) {
				snprintf(dev_s, sizeof(dev_s), "%d", dev_node);
			}
			if (job->buf_node >= 0) {
				snprintf(buf_s, sizeof(buf_s), "%d", job->buf_node);
			}
			if (job->buf_page_nbytes) {
				snprintf(pages_s, sizeof(pages_s), "%" PRIu64 " KiB",
					 job->buf_page_nbytes / 1024);
			}
			printf(" %-6" PRIu16 " %-8s %-20s %-11s %-12s %s\n", thread->cpu, cpu_s,
			       uri, dev_s, buf_s, pages_s);

			if ((dev_node >= 0) &&
			    (((job->cpu_node >= 0) && (job->cpu_node != dev_node)) ||
			     ((job->buf_node >= 0) && (job->buf_node != dev_node)))) {
				nremote++;
			}
		}
	}
	if (nremote) {
		printf(" Warning: %d job(s) run with their CPU or payload on another NUMA node "
		       "than their device\n",
		       nremote);
	}
}

static void
print_results(struct xnvmeperf_thread *threads, struct xnvmeperf_args *args)
{
	double *iops, *mibps, elapsed = 0;
	uint64_t *failed;
	char **cpus_bufs;
	const char **cpus;

	for (int t = 0; t < args->ncpus; t++) {
		if (threads[t].elapsed > elapsed) {
			elapsed = threads[t].elapsed;
		}
	}

	iops = calloc(args->ndevs, sizeof(*iops));
	mibps = calloc(args->ndevs, sizeof(*mibps));
	failed = calloc(args->ndevs, sizeof(*failed));
	cpus_bufs = calloc(args->ndevs, sizeof(*cpus_bufs));
	cpus = calloc(args->ndevs, sizeof(*cpus));
	if (!iops || !mibps || !failed || !cpus_bufs || !cpus) {
		goto done;
	}

	for (int d = 0; d < args->ndevs; d++) {
		double dev_iops = 0;
		int cpus_len = 0;

		cpus_bufs[d] = calloc(256, 1);
		if (!cpus_bufs[d]) {
			goto done;
		}

		for (int t = 0; t < args->ncpus; t++) {
			struct xnvmeperf_thread *thread = &threads[t];

			for (int j = 0; j < thread->njobs; j++) {
				if (strcmp(args->dev_uris[(thread->job_start + j) /
							  (int)args->nqueues],
					   args->dev_uris[d]) != 0) {
					continue;
				}

				dev_iops += (double)thread->jobs[j].io_completed / thread->elapsed;
				failed[d] += thread->jobs[j].io_failed;

				if (cpus_len > 0) {
					cpus_len += snprintf(cpus_bufs[d] + cpus_len,
							     256 - cpus_len, ",");
				}
				cpus_len += snprintf(cpus_bufs[d] + cpus_len, 256 - cpus_len,
						     "%" PRIu16, thread->cpu);
			}
		}

		iops[d] = dev_iops;
		mibps[d] = (dev_iops * (double)args->iosize) / (1024.0 * 1024.0);
		cpus[d] = cpus_bufs[d];
	}

	print_perf_results("xnvme perf-storage run", elapsed, args->dev_uris, args->ndevs, iops,
			   mibps, failed, cpus);
	print_locality(threads, args);

done:
	if (cpus_bufs) {
		for (int i = 0; i < args->ndevs; i++) {
			free(cpus_bufs[i]);
		}
	}
	free(cpus_bufs);
	free(cpus);
	free(failed);
	free(mibps);
	free(iops);
}

/**
 * Open all devices in args and derive their geometry.
 *
 * @param args  Benchmark arguments with dev_uris, ndevs, and opts
 * @param devs  Set to the opened devices; release them with xnvme_cli_dev_close_multi()
 * @return 0 on success, negative errno on error
 */
static int
xnvmeperf_open_devs(struct xnvmeperf_args *args, struct xnvme_dev ***devs)
{
	int err;

	err = xnvme_cli_dev_open_multi(args->dev_uris, args->ndevs, &args->opts, devs);
	if (err) {
		return err;
	}

	for (int i = 0; i < args->ndevs; i++) {
		err = xnvme_dev_derive_geo((*devs)[i]);
		if (err) {
			xnvme_cli_perr("Failed: xnvme_dev_derive_geo()", err);
			xnvme_cli_dev_close_multi(*devs, args->ndevs);
			return err;
		}
	}

	return 0;
}

/**
 * Runs a multi-threaded benchmark against all configured devices.
 *
 * Opens all devices, distributes them across CPU threads, and runs a
 * time-bounded async IO loop on each thread. Prints aggregated results
 * on completion.
 *
 * @param args  Benchmark arguments including devices, CPU mask, pattern, and timing
 * @return      0 on success, negative errno on error
 */
static int
xnvmeperf_run(struct xnvmeperf_args *args)
{
	struct xnvmeperf_thread *threads = NULL;
	struct xnvme_dev **devs;
	pthread_t *tids = NULL;
	int total_jobs, nthreads, err, thread_err = 0;

	// Pre-open all devices, as they can only be opened once.
	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		return err;
	}

	total_jobs = args->ndevs * (int)args->nqueues;

	// Underprovisioning: more threads than queues means threads would share a
	// queue, which is not safe. Require at least one queue per thread.
	if (args->ncpus > total_jobs) {
		fprintf(stderr,
			"Error: --cpumask or --cpulist specifies %" PRIu16 " threads but only %d "
			"queue(s) (%d device(s) x %d queue(s) each); "
			"increase --nqueues so every thread has its own queue\n",
			args->ncpus, total_jobs, args->ndevs, args->nqueues);
		err = -EINVAL;
		goto close_devs;
	}

	threads = calloc(args->ncpus, sizeof(*threads));
	tids = calloc(args->ncpus, sizeof(*tids));
	if (!threads || !tids) {
		err = -ENOMEM;
		xnvme_cli_perr("Failed: calloc()", err);
		goto close_devs;
	}

	// args->ncpus shrinks to the threads started when pthread_create() fails;
	// every thread initialized still has to be terminated.
	nthreads = args->ncpus;

	// Distribute job slots evenly across threads; overflow goes to the first
	// few threads one slot at a time.
	for (int i = 0; i < args->ncpus; i++) {
		int base = total_jobs / args->ncpus;
		int extra = total_jobs % args->ncpus;
		int start = i * base + (i < extra ? i : extra);
		int count = base + (i < extra ? 1 : 0);

		threads[i].cpu = args->cpus[i];
		threads[i].args = args;
		threads[i].ndevs = count;
		threads[i].job_start = start;
		threads[i].devs = devs;

		err = thread_init(&threads[i], args);
		if (err) {
			fprintf(stderr, "Failed: thread_init() for thread: %d, err: %d\n", i, err);
			goto term_threads;
		}
	}

	for (int i = 0; i < args->ncpus; i++) {
		err = pthread_create(&tids[i], NULL, thread_fn, &threads[i]);
		if (err) {
			xnvme_cli_perr("Failed: pthread_create()", err);
			args->ncpus = i;
			goto skip_reporting;
		}
	}

	if (args->report_freq != 0.0) {
		uint64_t report_freq_ns = (uint64_t)(args->report_freq * 1000000000.0);
		uint64_t runtime_ns = (uint64_t)args->time * 1000000000ULL;
		uint64_t deadline = report_freq_ns;
		uint64_t prev_completed = 0, prev_elapsed = 0;
		struct xnvme_timer timer = {0};

		xnvme_timer_start(&timer);
		print_intermediate_header();

		while (1) {
			struct timespec ts;
			uint64_t elapsed, wakeup;
			int running = 0;

			for (uint16_t i = 0; i < args->ncpus; i++) {
				running += !threads[i].done;
			}
			if (!running) {
				break;
			}

			xnvme_timer_stop(&timer);
			elapsed = xnvme_timer_elapsed_nsecs(&timer);
			if (elapsed >= runtime_ns) {
				break;
			}
			if (elapsed >= deadline) {
				print_intermediate_thread_result(
					threads, args, (double)elapsed / 1000000000.0,
					(double)(elapsed - prev_elapsed) / 1000000000.0,
					&prev_completed);
				prev_elapsed = elapsed;
				while (deadline <= elapsed) {
					deadline += report_freq_ns;
				}
				continue;
			}

			wakeup = deadline < runtime_ns ? deadline : runtime_ns;
			ts.tv_sec = (time_t)((wakeup - elapsed) / 1000000000ULL);
			ts.tv_nsec = (long)((wakeup - elapsed) % 1000000000ULL);
			nanosleep(&ts, NULL);
		}
	}

skip_reporting:
	for (int i = 0; i < args->ncpus; i++) {
		pthread_join(tids[i], NULL);
	}

	for (int i = 0; i < args->ncpus; i++) {
		if (threads[i].err) {
			fprintf(stderr, "Failed: thread: %d, err: %d\n", i, threads[i].err);
			thread_err = thread_err ? thread_err : threads[i].err;
		}
	}
	if (thread_err) {
		err = err ? err : thread_err;
		goto term_threads;
	}

	print_results(threads, args);

	for (int t = 0; t < args->ncpus; t++) {
		for (int j = 0; j < threads[t].njobs; j++) {
			int queue_err = threads[t].jobs[j].queue_err;

			if (!queue_err) {
				continue;
			}
			fprintf(stderr, "Failed: xnvme_queue_reap() on %s, err: %d\n",
				args->dev_uris[(threads[t].job_start + j) / (int)args->nqueues],
				queue_err);
			err = err ? err : queue_err;
		}
	}

term_threads:
	// The job threads allocated on --gpu-id; the GPU runtime's current device is per thread
	if (args->buf_host_bounce || args->gpu_buf) {
		xnvmeperf_gpu_set_device(args->opts.gpu_id);
	}
	for (int i = 0; i < nthreads; i++) {
		thread_term(&threads[i]);
	}

close_devs:
	xnvme_cli_dev_close_multi(devs, args->ndevs);
	free(threads);
	free(tids);

	return err;
}

/**
 * Fill `buf` with a verifiable per-LBA pattern.
 *
 * Each sector is filled with an "anum" background and then stamped with its
 * absolute LBA number in the first 8 bytes, or as many as it has. This allows readback
 * verification to confirm both data integrity and that the correct sector was returned.
 *
 * @param buf     Buffer to fill; must be at least `nbytes` bytes
 * @param nbytes  Total buffer size in bytes (must equal nlb * lba_size)
 * @param slba    Starting LBA of the first sector in the buffer
 * @param nlb     Number of logical blocks in the buffer
 */
int
fill_pattern(void *buf, size_t nbytes, uint64_t slba, uint16_t nlb)
{
	size_t lba_size = nbytes / nlb;
	int err;

	for (uint16_t i = 0; i < nlb; i++) {
		uint8_t *p = (uint8_t *)buf + i * lba_size;
		uint64_t lba = slba + i;

		err = xnvme_buf_fill(p, lba_size, "anum");
		if (err) {
			xnvme_cli_perr("xnvme_buf_fill()", err);
			return err;
		}

		err = xnvme_buf_memcpy(p, &lba, sizeof(lba) < lba_size ? sizeof(lba) : lba_size);
		if (err) {
			xnvme_cli_perr("xnvme_buf_memcpy()", err);
			return err;
		}
	}
	return 0;
}

/**
 * Verifies data integrity by writing and reading back a known pattern on each device.
 *
 * For each device: writes args->count sequential IOs with a per-LBA pattern,
 * then reads them back and compares against the expected pattern. Both phases
 * run with effective queue depth 1 to ensure buffer ordering correctness.
 *
 * @param args  Benchmark arguments
 * @return      0 on success, negative errno on the first device error, and -EIO when
 *              an IO failed or read back other than what was written
 */
static int
xnvmeperf_verify(struct xnvmeperf_args *args)
{
	struct xnvme_dev **devs;
	uint32_t nios = args->count;
	int unverified = 0, first_err = 0;
	int err;

	printf("\nxnvme perf-storage verify: iosize=%u, nios=%d\n", args->iosize, nios);
	printf("====================================================================\n");

	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		return err;
	}

	err = 0;
	for (int d = 0; d < args->ndevs; d++) {
		struct xnvme_dev *dev = devs[d];
		const struct xnvme_geo *geo = xnvme_dev_get_geo(dev);
		struct xnvmeperf_job job = {0};
		void *write_buf = NULL, *read_buf = NULL, *expect_buf = NULL;
		void *write_mbuf = NULL, *read_mbuf = NULL, *expect_mbuf = NULL;
		uint64_t mismatches = 0;

		err = setup_job(&job, dev, args, 1);
		if (err) {
			xnvme_cli_perr("Failed: setup_job()", err);
			goto next_dev;
		}

		write_buf = xnvme_buf_alloc(dev, args->iosize);
		read_buf = xnvme_buf_alloc(dev, args->iosize);
		expect_buf = malloc(args->iosize);
		if (!write_buf || !read_buf || !expect_buf) {
			err = errno ? -errno : -ENOMEM;
			xnvme_cli_perr("Failed: buffer allocation", err);
			goto next_dev;
		}

		job.mbuf_nbytes = geo->lba_extended ? 0 : (size_t)job.nlb * geo->nbytes_oob;
		if (job.mbuf_nbytes) {
			write_mbuf = xnvme_buf_alloc(dev, job.mbuf_nbytes);
			read_mbuf = xnvme_buf_alloc(dev, job.mbuf_nbytes);
			expect_mbuf = malloc(job.mbuf_nbytes);
			if (!write_mbuf || !read_mbuf || !expect_mbuf) {
				err = errno ? -errno : -ENOMEM;
				xnvme_cli_perr("Failed: metadata buffer allocation", err);
				goto next_dev;
			}
		}

		// Phase 1: Write known patterns
		job.opcode = XNVME_SPEC_NVM_WRITE_OPCODE;
		job.buf = write_buf;
		job.mbuf = write_mbuf;
		job.offset = 0;
		job.io_completed = 0;
		job.io_failed = 0;

		for (uint32_t i = 0; i < nios; i++) {
			uint64_t slba = job.offset;
			struct xnvme_cmd_ctx *ctx;

write:
			err = fill_pattern(write_buf, args->iosize, slba, job.nlb);
			if (!err && write_mbuf) {
				err = fill_pattern(write_mbuf, job.mbuf_nbytes, slba, job.nlb);
			}
			if (err) {
				fprintf(stderr, "Failed: fill_pattern() at IO %d, err: %d\n", i,
					err);
				break;
			}

			ctx = xnvme_queue_get_cmd_ctx(job.queue);
			while (!ctx && !job.queue_err) {
				job_complete(&job);
				ctx = xnvme_queue_get_cmd_ctx(job.queue);
			}
			if (!ctx) {
				err = job.queue_err;
				fprintf(stderr, "Failed: xnvme_queue_reap() at IO %d, err: %d\n",
					i, err);
				break;
			}

			err = submit_io(&job, ctx);
			if (err && !i && job.mbuf && (err == -ENOTSUP || err == -ENOSYS)) {
				xnvme_queue_put_cmd_ctx(job.queue, ctx);
				goto without_metadata;
			}
			if (err) {
				xnvme_queue_put_cmd_ctx(job.queue, ctx);
				fprintf(stderr, "Failed: write submit at IO %d\n", i);
				break;
			}

			// Wait for this write to complete before overwriting write_buf
			// with the next LBA's pattern; without this, all in-flight DMA
			// transfers read from whatever write_buf contains at completion time
			while (job.io_completed + job.io_failed < (uint64_t)(i + 1) &&
			       !job.queue_err) {
				job_complete(&job);
			}
			if (job.queue_err) {
				err = job.queue_err;
				fprintf(stderr, "Failed: xnvme_queue_reap() at IO %d, err: %d\n",
					i, err);
				break;
			}
			if (!i && job.mbuf && job.io_failed &&
			    refuses_metadata(job.failed_status)) {
				goto without_metadata;
			}
			if (!i && job.mbuf && !job.io_failed) {
				printf(" %-20s  metadata: %u bytes per LBA, in a buffer of its "
				       "own\n",
				       args->dev_uris[d], geo->nbytes_oob);
			}
			continue;

without_metadata:
			xnvme_buf_free(dev, write_mbuf);
			xnvme_buf_free(dev, read_mbuf);
			free(expect_mbuf);
			write_mbuf = read_mbuf = expect_mbuf = job.mbuf = NULL;
			job.mbuf_nbytes = 0;
			job.offset = slba;
			job.io_completed = job.io_failed = 0;
			printf(" %-20s  metadata: the backend takes no metadata buffer, the data "
			       "alone is verified\n",
			       args->dev_uris[d]);
			goto write;
		}
		job_drain(&job);
		if (err) {
			goto next_dev;
		}

		if (job.io_failed > 0) {
			fprintf(stderr, " %-20s  FAIL: %lu write errors\n", args->dev_uris[d],
				(unsigned long)job.io_failed);
			unverified = 1;
			goto next_dev;
		}

		// Phase 2: Read back and verify
		job.opcode = XNVME_SPEC_NVM_READ_OPCODE;
		job.buf = read_buf;
		job.mbuf = read_mbuf;
		job.offset = 0;
		job.io_completed = 0;
		job.io_failed = 0;

		for (uint32_t i = 0; i < nios; i++) {
			uint64_t slba;
			size_t diff = 0;

			err = xnvme_buf_clear(read_buf, args->iosize);
			if (!err && read_mbuf) {
				err = xnvme_buf_clear(read_mbuf, job.mbuf_nbytes);
			}
			if (err) {
				fprintf(stderr, "Failed: xnvme_buf_clear() at IO %d, err: %d\n", i,
					err);
				break;
			}

			struct xnvme_cmd_ctx *ctx = xnvme_queue_get_cmd_ctx(job.queue);
			while (!ctx && !job.queue_err) {
				job_complete(&job);
				ctx = xnvme_queue_get_cmd_ctx(job.queue);
			}
			if (!ctx) {
				err = job.queue_err;
				fprintf(stderr, "Failed: xnvme_queue_reap() at IO %d, err: %d\n",
					i, err);
				break;
			}

			slba = job.offset;

			err = submit_io(&job, ctx);
			if (err) {
				xnvme_queue_put_cmd_ctx(job.queue, ctx);
				fprintf(stderr, "Failed: read submit at IO %d\n", i);
				break;
			}

			while (job.io_completed + job.io_failed < (uint64_t)(i + 1) &&
			       !job.queue_err) {
				job_complete(&job);
			}
			if (job.queue_err) {
				err = job.queue_err;
				fprintf(stderr, "Failed: xnvme_queue_reap() at IO %d, err: %d\n",
					i, err);
				break;
			}

			err = fill_pattern(expect_buf, args->iosize, slba, job.nlb);
			if (err) {
				fprintf(stderr, "Failed: fill_pattern() at IO %d, err: %d\n", i,
					err);
				break;
			}

			err = xnvme_buf_diff(expect_buf, read_buf, args->iosize, &diff);
			if (err) {
				fprintf(stderr, "Failed: xnvme_buf_diff() at IO %d, err: %d\n", i,
					err);
				break;
			}
			if (diff) {
				fprintf(stderr, "  MISMATCH at slba=%lu (IO %d)\n",
					(unsigned long)slba, i);
				mismatches++;
				continue;
			}
			if (!read_mbuf) {
				continue;
			}

			err = fill_pattern(expect_mbuf, job.mbuf_nbytes, slba, job.nlb);
			if (!err) {
				err = xnvme_buf_diff(expect_mbuf, read_mbuf, job.mbuf_nbytes,
						     &diff);
			}
			if (err) {
				fprintf(stderr, "Failed: verifying metadata at IO %d, err: %d\n",
					i, err);
				break;
			}
			if (diff) {
				fprintf(stderr, "  MISMATCH in metadata at slba=%lu (IO %d)\n",
					(unsigned long)slba, i);
				mismatches++;
			}
		}
		job_drain(&job);

		printf(" %-20s  verified %d IOs, %lu mismatches, %lu failed\n", args->dev_uris[d],
		       nios, (unsigned long)mismatches, (unsigned long)job.io_failed);
		if (mismatches || job.io_failed) {
			unverified = 1;
		}

next_dev:
		if (err && !first_err) {
			first_err = err;
		}
		if (write_buf) {
			xnvme_buf_free(dev, write_buf);
		}
		if (read_buf) {
			xnvme_buf_free(dev, read_buf);
		}
		free(expect_buf);
		if (write_mbuf) {
			xnvme_buf_free(dev, write_mbuf);
		}
		if (read_mbuf) {
			xnvme_buf_free(dev, read_mbuf);
		}
		free(expect_mbuf);
		if (job.queue) {
			xnvme_queue_term(job.queue);
		}
		free(job.completions);
	}

	printf("====================================================================\n");

	xnvme_cli_dev_close_multi(devs, args->ndevs);
	return first_err ? first_err : (unverified ? -EIO : 0);
}

static int
xnvmeperf_cuda_run(struct xnvmeperf_args *args)
{
	struct xnvme_dev **devs;
	uint64_t *completed_per_dev, *failed_per_dev;
	double elapsed_s;
	float elapsed_ms = 0;
	void *ctx;
	int err;

	err = xnvmeperf_cuda_ctx_create(args->opts.gpu_id, &ctx);
	if (err) {
		return err;
	}

	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		goto destroy_ctx;
	}

	err = xnvmeperf_cuda_ctx_check(ctx);
	if (err) {
		xnvme_cli_perr("Failed: the open replaced the CUDA context", err);
		goto close_devs;
	}

	completed_per_dev = calloc(args->ndevs, sizeof(*completed_per_dev));
	failed_per_dev = calloc(args->ndevs, sizeof(*failed_per_dev));

	if (!completed_per_dev || !failed_per_dev) {
		err = -ENOMEM;
		xnvme_cli_perr("Failed: calloc()", err);
		free(completed_per_dev);
		free(failed_per_dev);
		goto close_devs;
	}

	err = xnvmeperf_cuda_run_io(devs, args, completed_per_dev, failed_per_dev, &elapsed_ms);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_cuda_run_io()", err);
		free(completed_per_dev);
		free(failed_per_dev);
		goto close_devs;
	}

	elapsed_s = elapsed_ms / 1000.0;
	{
		double iops[args->ndevs], mibps[args->ndevs];

		for (int i = 0; i < args->ndevs; i++) {
			double total_ios = (double)completed_per_dev[i];
			iops[i] = total_ios / elapsed_s;
			mibps[i] = (total_ios * args->iosize) / (elapsed_s * 1024.0 * 1024.0);
		}
		print_perf_results("xnvme perf-storage cuda-run", elapsed_s, args->dev_uris,
				   args->ndevs, iops, mibps, failed_per_dev, NULL);
	}

	free(completed_per_dev);
	free(failed_per_dev);

close_devs:
	xnvme_cli_dev_close_multi(devs, args->ndevs);
	if (!err) {
		err = xnvmeperf_cuda_ctx_check(ctx);
		if (err) {
			xnvme_cli_perr("Failed: the close replaced the CUDA context", err);
		}
	}
destroy_ctx:
	xnvmeperf_cuda_ctx_destroy(ctx);
	return err;
}

static int
xnvmeperf_cuda_verify(struct xnvmeperf_args *args)
{
	struct xnvme_dev **devs;
	void *ctx;
	int err;

	err = xnvmeperf_cuda_ctx_create(args->opts.gpu_id, &ctx);
	if (err) {
		return err;
	}

	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		goto destroy_ctx;
	}

	err = xnvmeperf_cuda_ctx_check(ctx);
	if (err) {
		xnvme_cli_perr("Failed: the open replaced the CUDA context", err);
		goto close_devs;
	}

	printf("\nxnvme perf-storage cuda-verify: iosize: %u, qdepth: %u, nqueues: %u\n",
	       args->iosize, args->qdepth, args->nqueues);
	printf("====================================================================\n");

	err = xnvmeperf_cuda_verify_io(devs, args);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_cuda_verify_io()", err);
	}

	printf("====================================================================\n");

close_devs:
	xnvme_cli_dev_close_multi(devs, args->ndevs);
	if (!err) {
		err = xnvmeperf_cuda_ctx_check(ctx);
		if (err) {
			xnvme_cli_perr("Failed: the close replaced the CUDA context", err);
		}
	}
destroy_ctx:
	xnvmeperf_cuda_ctx_destroy(ctx);
	return err;
}

static int
xnvmeperf_hip_run(struct xnvmeperf_args *args)
{
	struct xnvme_dev **devs;
	uint64_t *rounds_per_dev, *failed_per_dev;
	double elapsed_s;
	float elapsed_ms = 0;
	int err;

	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		return err;
	}

	rounds_per_dev = calloc(args->ndevs, sizeof(*rounds_per_dev));
	failed_per_dev = calloc(args->ndevs, sizeof(*failed_per_dev));

	if (!rounds_per_dev || !failed_per_dev) {
		err = -ENOMEM;
		xnvme_cli_perr("Failed: calloc()", err);
		free(rounds_per_dev);
		free(failed_per_dev);
		goto close_devs;
	}

	err = xnvmeperf_hip_run_io(devs, args, rounds_per_dev, failed_per_dev, &elapsed_ms);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_hip_run_io()", err);
		free(rounds_per_dev);
		free(failed_per_dev);
		goto close_devs;
	}

	elapsed_s = elapsed_ms / 1000.0;
	{
		double iops[args->ndevs], mibps[args->ndevs];

		for (int i = 0; i < args->ndevs; i++) {
			double total_ios = (double)rounds_per_dev[i] * args->qdepth;
			iops[i] = total_ios / elapsed_s;
			mibps[i] = (total_ios * args->iosize) / (elapsed_s * 1024.0 * 1024.0);
		}
		print_perf_results("xnvmeperf hip-run", elapsed_s, args->dev_uris, args->ndevs,
				   iops, mibps, failed_per_dev, NULL);
	}

	free(rounds_per_dev);
	free(failed_per_dev);

close_devs:
	xnvme_cli_dev_close_multi(devs, args->ndevs);
	return err;
}

static int
xnvmeperf_hip_verify(struct xnvmeperf_args *args)
{
	struct xnvme_dev **devs;
	int err;

	err = xnvmeperf_open_devs(args, &devs);
	if (err) {
		return err;
	}

	printf("\nxnvmeperf hip-verify: iosize: %u, qdepth: %u, nqueues: %u\n", args->iosize,
	       args->qdepth, args->nqueues);
	printf("====================================================================\n");

	err = xnvmeperf_hip_verify_io(devs, args);
	if (err) {
		xnvme_cli_perr("Failed: xnvmeperf_hip_verify_io()", err);
	}

	printf("====================================================================\n");

	xnvme_cli_dev_close_multi(devs, args->ndevs);
	return err;
}

static enum iopattern
str_to_iopattern(const char *name)
{
	static const struct {
		const char *name;
		enum iopattern pat;
	} patterns[] = {
		{"read", IOPATTERN_READ},
		{"write", IOPATTERN_WRITE},
		{"randread", IOPATTERN_RANDREAD},
		{"randwrite", IOPATTERN_RANDWRITE},
	};

	for (size_t i = 0; i < sizeof(patterns) / sizeof(*patterns); i++) {
		if (strcmp(name, patterns[i].name) == 0) {
			return patterns[i].pat;
		}
	}
	return 0;
}

/**
 * Parse the subset of CLI arguments common to all sub-commands: devices, iosize, and opts.
 *
 * @return 0 on success, negative errno on validation failure
 */
static int
parse_common_args(struct xnvme_cli *cli, struct xnvmeperf_args *args)
{
	int err = 0;

	args->ndevs = cli->args.posn_count;
	if (args->ndevs <= 0) {
		err = -EINVAL;
		xnvme_cli_perr("Error: at least one device URI is required", err);
		return err;
	}
	args->dev_uris = cli->args.posn;

	args->iosize = cli->args.iosize;
	if (!args->iosize || !xnvme_is_pow2(args->iosize)) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --iosize must be a power of 2", err);
		return err;
	}

	args->opts = (struct xnvme_opts){0};
	xnvme_opts_set_defaults(&args->opts);
	xnvme_cli_to_opts(cli, &args->opts);
	args->queue_opts = cli->args.p2p_cq_mirror ? XNVME_QUEUE_P2P_CQ_MIRROR : 0;
	args->queue_opts |= cli->args.sq_hostmem ? XNVME_QUEUE_SQ_HOSTMEM : 0;

	args->completion = XNVMEPERF_COMPLETION_CB;
	if (cli->args.completion && !strcmp(cli->args.completion, "reap")) {
		args->completion = XNVMEPERF_COMPLETION_REAP;
		args->queue_opts |= XNVME_QUEUE_REAP;
	} else if (cli->args.completion && strcmp(cli->args.completion, "cb")) {
		err = -EINVAL;
		fprintf(stderr, "Error: unknown completion '%s', use 'cb' or 'reap': err(%d)\n",
			cli->args.completion, err);
		return err;
	}

	return err;
}

/**
 * Parse the full set of run sub-command arguments into @p args.
 * Calls parse_common_args() then adds iopattern, qdepth, and runtime.
 *
 * @return 0 on success, negative errno on validation failure
 */
static int
parse_run_args(struct xnvme_cli *cli, struct xnvmeperf_args *args)
{
	int err = 0;

	err = parse_common_args(cli, args);
	if (err) {
		return err;
	}

	args->gpu_buf = !strcmp(args->opts.be, "io_uring_dmabuf");

	err = xnvmeperf_dmabuf_describe(cli, &args->dmabuf);
	if (err) {
		return err;
	}
	if (cli->given[XNVME_CLI_OPT_DMABUF_FD]) {
#ifdef __linux__
		off_t nbytes;

		if (args->gpu_buf || cli->given[XNVME_CLI_OPT_BUF_HOST_BOUNCE]) {
			err = -EINVAL;
			xnvme_cli_perr("Error: --dmabuf-fd is the payloads' memory, as "
				       "--buf-host-bounce and io_uring_dmabuf's are",
				       err);
			return err;
		}
		nbytes = lseek(args->dmabuf.dmabuf_fd, 0, SEEK_END);
		if (nbytes <= 0) {
			err = nbytes < 0 ? -errno : -EINVAL;
			xnvme_cli_perr("Error: --dmabuf-fd is no dma-buf this process holds", err);
			return err;
		}
		args->dmabuf_nbytes = (size_t)nbytes;
		if ((args->dmabuf_nbytes % 4096) ||
		    (args->dmabuf_nbytes < dmabuf_slice_nbytes(args))) {
			err = -EINVAL;
			xnvme_cli_perr(
				"Error: --dmabuf-fd takes a dma-buf of whole pages, at least "
				"--iosize rounded up to a page",
				err);
			return err;
		}
		// addresses for the payloads to be named by, which nothing reads or writes
		args->dmabuf_va = mmap(NULL, args->dmabuf_nbytes, PROT_NONE,
				       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (args->dmabuf_va == MAP_FAILED) {
			err = -errno;
			args->dmabuf_va = NULL;
			xnvme_cli_perr("Error: no addresses for the dma-buf", err);
			return err;
		}
#else
		err = -ENOTSUP;
		xnvme_cli_perr("Error: --dmabuf-fd takes a dma-buf, which is a Linux interface",
			       err);
		return err;
#endif
	}

	if (!cli->args.iopattern) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --iopattern is required", err);
		return err;
	}
	args->pattern = str_to_iopattern(cli->args.iopattern);
	if (!args->pattern) {
		err = -EINVAL;
		fprintf(stderr, "Error: unknown iopattern '%s': err(%d)\n", cli->args.iopattern,
			err);
		return err;
	}

	args->qdepth = cli->args.qdepth;
	if (!args->qdepth || !xnvme_is_pow2(args->qdepth)) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --qdepth must be a power of 2", err);
		return err;
	}

	args->time = cli->args.runtime;
	if (!args->time) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --time must be a positive integer", err);
		return err;
	}

	args->report_freq = cli->args.report_freq;
	if (args->report_freq != 0.0 && args->report_freq < 0.001) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --report-freq must be 0 or at least 0.001", err);
		return err;
	}
	if (args->report_freq > args->time) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --report-freq cannot be more than the runtime", err);
		return err;
	}

	args->nqueues = cli->args.nqueues ? cli->args.nqueues : 1;

	/* One warp per group; qdepth is a power of 2, so this divides it */
	args->nbatches = args->qdepth / 32 ? args->qdepth / 32 : 1;

	args->ncpus = cli->args.ncpus;
	args->cpus = cli->args.cpus;

	args->buf_host_bounce = cli->args.buf_host_bounce;
	if (args->buf_host_bounce &&
	    (args->gpu_buf || strstr(args->opts.be, "cuda") || strstr(args->opts.be, "hip"))) {
		err = -EINVAL;
		fprintf(stderr,
			"Error: --buf-host-bounce reads into host memory and copies to the GPU;"
			" use a host backend (e.g. --be upcie), not '%s': err(%d)\n",
			args->opts.be, err);
		return err;
	}

	return err;
}

/**
 * Derive uPCIe host/device heap sizes from the workload and write them into
 * args->opts. Deliberately overshoots to keep the estimate simple: every queue
 * gets a fixed control-structure slab, and data buffers land on the host heap
 * for the host backends or on the device heap for the GPU backends (qdepth
 * buffers per queue vs one reused host buffer).
 */
static void
derive_heap_sizes(struct xnvmeperf_args *args)
{
	int is_gpu = strstr(args->opts.be, "cuda") || strstr(args->opts.be, "hip");
	size_t nq = args->nqueues ? args->nqueues : 1;
	size_t qd = args->qdepth ? args->qdepth : 1;
	size_t queues = (size_t)args->ndevs * nq;
	size_t iosize = args->iosize;

	size_t bounce_cap = (128UL << 20) / iosize;
	if (bounce_cap < 1) {
		bounce_cap = 1;
	}
	size_t data_bufs = args->buf_host_bounce ? (qd < bounce_cap ? qd : bounce_cap) : 1;
	args->opts.host_heap_size = xnvme_util_heap_size(queues, is_gpu ? 0 : data_bufs * iosize);
	if (args->buf_host_bounce) {
		/* Headroom for per-buffer heap overhead and the hugepages a served homi shares;
		 * under the ~4 GiB where the DMA mapping collides in the GPU's IOMMU aperture */
		args->opts.host_heap_size =
			(size_t)queues * (64UL << 20) + 3UL * queues * data_bufs * iosize;
	}
	printf("- host_heap_size: %zu bytes\n", args->opts.host_heap_size);

	if (is_gpu) {
		args->opts.device_heap_size = xnvme_util_heap_size(queues, qd * iosize);
		printf("- device_heap_size: %zu bytes\n", args->opts.device_heap_size);
	}
}

static int
sub_run(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_run_args(cli, &args);
	if (err) {
		return err;
	}

	if (!args.ncpus) {
		err = -EINVAL;
		xnvme_cli_perr("Error: Either --cpumask or --cpulist must be given", err);
		return err;
	}

	print_run_args(&args, cli->args.iopattern, false);
	derive_heap_sizes(&args);

	err = xnvmeperf_run(&args);
	return err;
}

static int
sub_verify(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_common_args(cli, &args);
	if (err) {
		return err;
	}

	if (!cli->args.count) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --count must be a positive integer", err);
		return err;
	}
	args.count = (uint32_t)cli->args.count;

	args.qdepth = 1;
	args.pattern = IOPATTERN_VERIFY;

	derive_heap_sizes(&args);

	return xnvmeperf_verify(&args);
}

static int
sub_cuda_run(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_run_args(cli, &args);
	if (err) {
		return err;
	}

	if (!args.opts.be[0]) {
		snprintf(args.opts.be, sizeof(args.opts.be), "%s", "upcie-cuda");
	} else if (strcmp(args.opts.be, "upcie-cuda") != 0) {
		err = -EINVAL;
		fprintf(stderr, "Error: cuda-run requires --be upcie-cuda, got '%s': err(%d)\n",
			args.opts.be, err);
		return err;
	}

	print_run_args(&args, cli->args.iopattern, false);
	derive_heap_sizes(&args);

	return xnvmeperf_cuda_run(&args);
}

static int
sub_cuda_verify(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_common_args(cli, &args);
	if (err) {
		return err;
	}

	if (!args.opts.be[0]) {
		snprintf(args.opts.be, sizeof(args.opts.be), "%s", "upcie-cuda");
	} else if (strcmp(args.opts.be, "upcie-cuda") != 0) {
		err = -EINVAL;
		fprintf(stderr, "Error: cuda-verify requires --be upcie-cuda, got '%s': err(%d)\n",
			args.opts.be, err);
		return err;
	}

	args.qdepth = cli->args.qdepth;
	if (!args.qdepth || !xnvme_is_pow2(args.qdepth)) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --qdepth must be a power of 2", err);
		return err;
	}

	args.nqueues = cli->args.nqueues ? cli->args.nqueues : 1;

	derive_heap_sizes(&args);

	return xnvmeperf_cuda_verify(&args);
}

static int
sub_hip_run(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_run_args(cli, &args);
	if (err) {
		return err;
	}

	if (!args.opts.be[0]) {
		snprintf(args.opts.be, sizeof(args.opts.be), "%s", "upcie-hip");
	} else if (strcmp(args.opts.be, "upcie-hip") != 0) {
		err = -EINVAL;
		fprintf(stderr, "Error: hip-run requires --be upcie-hip, got '%s': err(%d)\n",
			args.opts.be, err);
		return err;
	}

	print_run_args(&args, cli->args.iopattern, true);
	derive_heap_sizes(&args);

	return xnvmeperf_hip_run(&args);
}

static int
sub_hip_verify(struct xnvme_cli *cli)
{
	struct xnvmeperf_args args = {0};
	int err;

	err = parse_common_args(cli, &args);
	if (err) {
		return err;
	}

	if (!args.opts.be[0]) {
		snprintf(args.opts.be, sizeof(args.opts.be), "%s", "upcie-hip");
	} else if (strcmp(args.opts.be, "upcie-hip") != 0) {
		err = -EINVAL;
		fprintf(stderr, "Error: hip-verify requires --be upcie-hip, got '%s': err(%d)\n",
			args.opts.be, err);
		return err;
	}

	args.qdepth = cli->args.qdepth;
	if (!args.qdepth || !xnvme_is_pow2(args.qdepth)) {
		err = -EINVAL;
		xnvme_cli_perr("Error: --qdepth must be a power of 2", err);
		return err;
	}

	args.nqueues = cli->args.nqueues ? cli->args.nqueues : 1;

	derive_heap_sizes(&args);

	return xnvmeperf_hip_verify(&args);
}

static struct xnvme_cli_sub g_subs[] = {
	{
		"run",
		"Run a benchmark against the given devices",
		"Run a time-bounded async IO benchmark against one or more NVMe devices. "
		"Devices are distributed across CPU threads pinned by --cpumask or --cpulist. "
		"With --be 'io_uring_dmabuf' the IO buffers are allocated on the GPU given by "
		"--gpu-id and exported as a dma-buf for the kernel to DMA into. With "
		"--dmabuf-fd they are slices of a dma-buf the process inherited, from any "
		"exporter, which the CPU never reads or writes; --dmabuf-kind says whether it "
		"holds "
		"host or device memory, and --dmabuf-owner the PCI address of the device.",
		sub_run,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOPATTERN, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_RUNTIME, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_CPUMASK, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SUBNQN, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DIRECT, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_POLL_IO, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_POLL_SQ, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_REPORT_FREQ, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_P2P_CQ_MIRROR, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_BUF_HOST_BOUNCE, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_DMABUF_FD, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_KIND, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DMABUF_OWNER, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_COMPLETION, XNVME_CLI_LOPT},
		},
	},
	{
		"verify",
		"Verify data integrity by writing and reading back a known pattern",
		"For each device: writes --count sequential IOs with a per-LBA pattern, "
		"then reads them back and compares against the expected data.",
		sub_verify,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_COUNT, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SUBNQN, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_DIRECT, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_POLL_IO, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_POLL_SQ, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_P2P_CQ_MIRROR, XNVME_CLI_LFLG},
			{XNVME_CLI_OPT_COMPLETION, XNVME_CLI_LOPT},
		},
	},
	{
		"cuda-run",
		"Run a GPU benchmark against the given devices (requires upcie-cuda backend)",
		"Run a time-bounded GPU NVMe I/O benchmark against one or more devices. "
		"All devices run in parallel: one CUDA block per queue, all queues launched "
		"in a single kernel. All devices must use the same LBA size.",
		sub_cuda_run,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOPATTERN, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_RUNTIME, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_REPORT_FREQ, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SQ_HOSTMEM, XNVME_CLI_LFLG},
		},
	},
	{
		"cuda-verify",
		"Verify GPU NVMe I/O data integrity (requires upcie-cuda backend)",
		"Write an LBA-stamped pattern to each device through GPU queues and read "
		"it back, verifying that the data matches. Uses the same queue topology "
		"as cuda-run so results are directly comparable.",
		sub_cuda_verify,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SQ_HOSTMEM, XNVME_CLI_LFLG},
		},
	},
	{
		"hip-run",
		"Run a GPU benchmark against the given devices (requires upcie-hip backend)",
		"Run a time-bounded GPU NVMe I/O benchmark against one or more devices.\n"
		"All devices run in parallel: one HIP block per queue, all queues launched\n"
		"in a single kernel. All devices must use the same LBA size.",
		sub_hip_run,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOPATTERN, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_RUNTIME, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SQ_HOSTMEM, XNVME_CLI_LFLG},
		},
	},
	{
		"hip-verify",
		"Verify GPU NVMe I/O data integrity (requires upcie-hip backend)",
		"Write an LBA-stamped pattern to each device through GPU queues and read\n"
		"it back, verifying that the data matches. Uses the same queue topology\n"
		"as hip-run so results are directly comparable.\n"
		"NOTE: this writes to the device.",
		sub_hip_verify,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSN},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_NQUEUES, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LREQ},
			{XNVME_CLI_OPT_ORCH_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_BE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_GPU_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_HOMI_ID, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_SQ_HOSTMEM, XNVME_CLI_LFLG},
		},
	},
};

struct xnvme_cli g_xnvmeperf_storage_cli = {
	.title = "xnvme perf-storage - I/O benchmarks against NVMe devices",
	.vcs = XNVME_VCS_TAG,
	.descr_short = "Run I/O benchmarks against NVMe devices",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};
