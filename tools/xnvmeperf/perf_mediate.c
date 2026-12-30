// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * xnvme perf-mediate: the cost per I/O of mediating NVMe reads through a server
 * =============================================================================
 *
 * Opens each controller on vfio-pci with the NVMe driver of the upcie backend, with one iommufd
 * and one IOAS for all of them, since controllers in one IOMMU group cannot be bound to different
 * iommufds. In direct mode each client thread submits to an I/O queue pair of its own. In mediate
 * mode each client places the same reads as requests in a ring, and one server thread checks them
 * with mediate(), as a HOMI server that mediates I/O would, and submits them on the client's
 * queue pair.
 */
#include <xnvme_be_upcie.h>
#include <libxnvme.h>
#include <xnvme_vcs.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define HEAP_NBYTES (64ULL << 20)
#define HEAP_IOVA_BASE (4ULL << 30) ///< The heap of controller i is at HEAP_NBYTES * i above it
#define MAX_CTRLRS 4
#define MAX_CLIENTS 16
#define SLOTS 1024   ///< Entries of a client's request and completion rings
#define CREDITS 512  ///< Requests a client may have outstanding
#define NVME_QD 1024 ///< Entries of a client's submission and completion queues
#define NREGIONS 64
#define PAGE 4096ULL
#define MDTS (512 * 1024)

/// A client's request: buffers named by region handle and offset, never by address
struct mreq {
	uint16_t tag;
	uint8_t opc;
	uint8_t flags;
	uint32_t nsid;
	uint64_t slba;
	uint32_t nlb;
	uint32_t region;
	uint32_t gen;
	uint32_t nbytes;
	uint64_t offset;
	uint8_t rsvd[24];
};
_Static_assert(sizeof(struct mreq) == 64, "mreq");

struct mcpl {
	uint16_t tag;
	uint16_t status;
	uint32_t rsvd;
};

struct sqe {
	uint8_t opc;
	uint8_t fuse;
	uint16_t cid;
	uint32_t nsid;
	uint64_t rsvd;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
_Static_assert(sizeof(struct sqe) == 64, "sqe");

struct reqring {
	_Alignas(64) _Atomic uint64_t head;
	_Alignas(64) _Atomic uint64_t tail;
	_Alignas(64) struct mreq slots[SLOTS];
};

struct cplring {
	_Alignas(64) _Atomic uint64_t head;
	_Alignas(64) _Atomic uint64_t tail;
	_Alignas(64) struct mcpl slots[SLOTS];
};

/// Server-private state of one client, which the client cannot write
struct region {
	uint64_t iova;
	uint64_t nbytes;
	uint32_t gen;
	uint32_t inflight;
};

struct grant {
	uint64_t opc_allowed[4];
	uint32_t nsid;
	uint32_t lbads;
	uint64_t nlba;
	struct region regions[NREGIONS];
	uint32_t nregions;
};

struct server {
	struct grant g;
	uint16_t cid_tag[NVME_QD];
	uint32_t cid_region[NVME_QD];
	uint16_t free_cids[NVME_QD];
	uint32_t nfree;
	uint64_t *prplists; ///< One page of PRP entries per cid
	uint64_t prplists_iova;
};

struct ctrlr {
	const char *bdf;
	struct upcie_aspace_mem mem; ///< Under the controller's heap
	struct dmamem_heap heap;
	struct nvme_controller nvme;
	int mem_alive, dev_alive, heap_alive, nvme_alive;
	int keep; ///< The memory under the heap stays to the end of the process
	uint32_t lbads;
	uint64_t nlba;
	uint64_t nuse;
	uint8_t flbas;
	uint8_t dps;
	int celsius[2];
};

struct client {
	int index;
	int cpu;
	struct ctrlr *ctrlr;
	struct nvme_qpair qp;
	size_t sq_off, cq_off, prp_off, buf_off;
	uint64_t buf_iova;
	struct reqring *req;
	struct cplring *cpl;
	_Alignas(64) _Atomic uint64_t ncpl;
	_Atomic uint64_t nerr;
	_Atomic uint64_t busy;
	_Atomic int drained;
};

struct args {
	int mediated;
	int nclients;
	int qdepth;
	int seconds;
	int server_cpu;
	int client_cpus[MAX_CLIENTS];
	uint32_t iosize;
	uint64_t pace_ns;
	char uris[MAX_CTRLRS * 32]; ///< A copy of the uri argument, split at its commas
	const char *bdfs[MAX_CTRLRS];
	int nbdfs;
};

static struct upcie_aspace g_aspace; ///< The IOAS all controllers share
static struct ctrlr g_ctrlrs[MAX_CTRLRS];
static struct client g_clients[MAX_CLIENTS];
static int g_nclients, g_qdepth;
static uint32_t g_io_nbytes = 4096;
static _Atomic int g_stop;
static _Atomic uint64_t g_server_busy;
static uint64_t g_pace_tsc;

/// Per thread: doorbell writes and the cycles they took, passes that did work and the entries
static __thread uint64_t tl_db_cycles, tl_ndb, tl_passes, tl_entries;
static _Atomic uint64_t g_db_cycles, g_ndb, g_passes, g_entries;

static double
now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	sched_setaffinity(0, sizeof(set), &set);
}

/**
 * Check a client's request and translate it into a submission entry
 *
 * @return 0 with sqe filled in, or the NVMe status to complete the request with
 */
static int
mediate(struct server *srv, const struct mreq *r, uint16_t cid, struct sqe *sqe)
{
	const struct grant *g = &srv->g;
	const struct region *reg;
	uint64_t addr, first;

	if (!(g->opc_allowed[r->opc >> 6] & (1ULL << (r->opc & 63))) || r->flags) {
		return 0x01; // Invalid Command Opcode
	}
	if (r->nsid != g->nsid) {
		return 0x0B; // Invalid Namespace or Format
	}
	if (!r->nlb || (r->nlb > g->nlba) || (r->slba > g->nlba - r->nlb)) {
		return 0x80; // LBA Out of Range
	}
	if ((r->nbytes != ((uint64_t)r->nlb << g->lbads)) || (r->nbytes > MDTS)) {
		return 0x02; // Invalid Field in Command
	}
	if ((r->region >= g->nregions) || (g->regions[r->region].gen != r->gen)) {
		return 0x02;
	}
	reg = &g->regions[r->region];
	if ((r->offset > reg->nbytes) || (r->nbytes > reg->nbytes - r->offset) ||
	    (r->offset & 3)) {
		return 0x02;
	}

	memset(sqe, 0, sizeof(*sqe));
	sqe->opc = r->opc;
	sqe->cid = cid;
	sqe->nsid = r->nsid;
	sqe->cdw10 = (uint32_t)r->slba;
	sqe->cdw11 = (uint32_t)(r->slba >> 32);
	sqe->cdw12 = r->nlb - 1;

	addr = reg->iova + r->offset;
	first = PAGE - (addr & (PAGE - 1));
	sqe->prp1 = addr;
	if (r->nbytes <= first) {
		return 0;
	}
	if (r->nbytes - first <= PAGE) {
		sqe->prp2 = addr + first;
		return 0;
	}
	{
		uint64_t *list = &srv->prplists[(uint64_t)cid * (PAGE / 8)];
		uint64_t page = addr + first, end = addr + r->nbytes;
		uint32_t n = 0;

		for (; page < end; page += PAGE) {
			list[n++] = page;
		}
		sqe->prp2 = srv->prplists_iova + (uint64_t)cid * PAGE;
	}
	return 0;
}

static void
db_write(void *db, uint32_t value)
{
	uint64_t t = __rdtsc();

	mmio_write32(db, 0, value);
	tl_db_cycles += __rdtsc() - t;
	tl_ndb += 1;
}

static void
sqdb_update(struct nvme_qpair *qp)
{
	if (qp->tail == qp->tail_last_written) {
		return;
	}
	dma_wmb();
	db_write(qp->sqdb, qp->tail);
	qp->tail_last_written = qp->tail;
}

static void
stats_publish(void)
{
	atomic_fetch_add(&g_db_cycles, tl_db_cycles);
	atomic_fetch_add(&g_ndb, tl_ndb);
	atomic_fetch_add(&g_passes, tl_passes);
	atomic_fetch_add(&g_entries, tl_entries);
}

static uint64_t
xorshift(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

static uint64_t
random_slba(struct client *c, uint64_t *seed)
{
	uint64_t nlb = g_io_nbytes >> c->ctrlr->lbads;

	return (xorshift(seed) % (c->ctrlr->nlba / nlb)) * nlb;
}

/**
 * Leave the heap and the memory under it to the end of the process
 *
 * For -EBUSY from the controller's open and close: Bus Master could not be cleared on a controller
 * that did not disable, so it may still DMA into the admin queue.
 */
static void
ctrlr_keep_memory(struct ctrlr *c)
{
	fprintf(stderr,
		"# %s: the controller may still DMA into the admin queue; keeping its "
		"memory\n",
		c->bdf);
	c->heap_alive = 0;
	c->keep = 1;
}

static void
ctrlr_close(struct ctrlr *c)
{
	if (c->nvme_alive) {
		if (nvme_controller_close(&c->nvme, &c->heap) == -EBUSY) {
			ctrlr_keep_memory(c);
		}
		c->nvme_alive = 0;
	}
	if (c->heap_alive) {
		dmamem_heap_term(&c->heap);
		c->heap_alive = 0;
	}
	if (c->dev_alive) {
		upcie_aspace_device_close(&g_aspace, &c->nvme.dev);
		c->dev_alive = 0;
	}
	if (c->mem_alive && !c->keep) {
		upcie_aspace_mem_free(&c->mem);
		c->mem_alive = 0;
	}
}

/**
 * Allocate the memory under the controller's heap and map it at HEAP_IOVA_BASE
 *
 * Not upcie_aspace_mem_alloc(), which maps the memory at an IOVA equal to its address: on an IOMMU
 * with 39 address bits that is above the aperture, and as an IOAS without a device takes any IOVA,
 * only the first upcie_aspace_device_open() fails, with -EADDRINUSE.
 */
static int
ctrlr_mem_alloc(struct ctrlr *c)
{
	struct upcie_aspace_mem *mem = &c->mem;
	uint64_t iova = HEAP_IOVA_BASE + (uint64_t)(c - g_ctrlrs) * HEAP_NBYTES;
	int err;

	memset(mem, 0, sizeof(*mem));
	mem->dmem.fd = -1;
	err = hostmem_config_init(&mem->config);
	if (err) {
		return err;
	}

	return dmamem_from_memfd_at(
		&mem->dmem, &g_aspace.iommufd, HEAP_NBYTES, (size_t)mem->config.hugepgsz,
		IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE | IOMMU_IOAS_MAP_FIXED_IOVA,
		iova);
}

/// Open the controller into the IOAS all controllers share, with a heap of its own
static int
ctrlr_open(struct ctrlr *c, const char *bdf)
{
	int err;

	c->bdf = bdf;
	err = ctrlr_mem_alloc(c);
	if (err) {
		fprintf(stderr, "FAILED: ctrlr_mem_alloc(); err(%d)\n", err);
		return err;
	}
	c->mem_alive = 1;

	err = upcie_aspace_device_open(&g_aspace, &c->nvme.dev, bdf);
	if (err) {
		fprintf(stderr, "FAILED: upcie_aspace_device_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	c->dev_alive = 1;

	err = dmamem_heap_init(&c->heap, &c->mem.dmem, 4096);
	if (err) {
		fprintf(stderr, "FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}
	c->heap_alive = 1;

	err = nvme_controller_open(&c->nvme, &c->heap);
	if (err == -EBUSY) {
		ctrlr_keep_memory(c);
	}
	if (err) {
		fprintf(stderr, "FAILED: nvme_controller_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	c->nvme_alive = 1;

	return 0;
}

/// The composite temperature in degrees Celsius, from the SMART / Health Information log page
static int
ctrlr_temperature(struct ctrlr *ctrlr)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	size_t off = 0;
	uint8_t *buf;
	int celsius = -273;

	if (dmamem_heap_alloc_aligned(&ctrlr->heap, 4096, 4096, &off)) {
		return celsius;
	}
	buf = dmamem_heap_at_va(&ctrlr->heap, off);
	cmd.opc = 0x02;
	cmd.nsid = 0xFFFFFFFF;
	cmd.prp1 = dmamem_heap_at_iova(&ctrlr->heap, off);
	cmd.cdw10 = (127u << 16) | 0x02;
	if (!nvme_qpair_submit_sync(&ctrlr->nvme.aq, &cmd, ctrlr->nvme.base.admin_timeout_ms,
				    &cpl)) {
		celsius = (buf[1] | (buf[2] << 8)) - 273;
	}
	dmamem_heap_free(&ctrlr->heap, off);
	return celsius;
}

/**
 * Format NVM of namespace 1 with its current LBA format and protection, without a secure erase,
 * so that every LBA reads as deallocated
 */
static int
ns_format(struct ctrlr *ctrlr)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};

	cmd.opc = 0x80;
	cmd.nsid = 1;
	cmd.cdw10 = (ctrlr->flbas & 0x1F) | ((uint32_t)(ctrlr->dps & 0x7) << 5) |
		    ((uint32_t)((ctrlr->dps >> 3) & 1) << 8) |
		    ((uint32_t)((ctrlr->flbas >> 5) & 0x3) << 12);
	return nvme_qpair_submit_sync(&ctrlr->nvme.aq, &cmd, 600000, &cpl);
}

/// Identify Namespace 1: its size and LBA data size
static int
ns_identify(struct ctrlr *ctrlr)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	uint8_t *buf, flbas;
	size_t off = 0;
	int err;

	err = dmamem_heap_alloc_aligned(&ctrlr->heap, 4096, 4096, &off);
	if (err) {
		return err;
	}
	buf = dmamem_heap_at_va(&ctrlr->heap, off);
	memset(buf, 0, 4096);
	cmd.opc = 0x6;
	cmd.nsid = 1;
	cmd.prp1 = dmamem_heap_at_iova(&ctrlr->heap, off);
	err = nvme_qpair_submit_sync(&ctrlr->nvme.aq, &cmd, ctrlr->nvme.base.admin_timeout_ms,
				     &cpl);
	if (!err) {
		memcpy(&ctrlr->nlba, buf, sizeof(ctrlr->nlba));
		memcpy(&ctrlr->nuse, buf + 16, sizeof(ctrlr->nuse));
		ctrlr->flbas = buf[26];
		ctrlr->dps = buf[29];
		flbas = (buf[26] & 0xF) | ((buf[26] >> 1) & 0x30);
		ctrlr->lbads = buf[128 + 4 * flbas + 2];
	}
	dmamem_heap_free(&ctrlr->heap, off);
	return err;
}

static void
sq_put(struct nvme_qpair *qp, const struct sqe *sqe)
{
	struct nvme_command cmd;

	memcpy(&cmd, sqe, sizeof(cmd));
	nvme_qpair_enqueue(qp, &cmd);
}

/// Reap what the controller completed and return the count; the CQ doorbell is written once
static uint32_t
cq_reap(struct nvme_qpair *qp, void (*fn)(void *, const struct nvme_completion *), void *arg)
{
	volatile struct nvme_completion *cq = qp->cq;
	uint32_t n = 0;

	for (;;) {
		struct nvme_completion cpl;

		if ((cq[qp->head].status & 1) != qp->phase) {
			break;
		}
		dma_rmb();
		cpl = *(struct nvme_completion *)&cq[qp->head];
		qp->head += 1;
		if (qp->head == qp->depth) {
			qp->head = 0;
			qp->phase ^= 1;
		}
		fn(arg, &cpl);
		n += 1;
	}
	if (n) {
		db_write(qp->cqdb, qp->head);
	}
	return n;
}

static void
direct_cpl(void *arg, const struct nvme_completion *cpl)
{
	struct client *c = arg;

	if ((cpl->status >> 1) & 0x7FF) {
		atomic_fetch_add_explicit(&c->nerr, 1, memory_order_relaxed);
	}
	nvme_request_free(c->qp.rpool, cpl->cid);
}

static void *
direct_run(void *arg)
{
	struct client *c = arg;
	uint64_t seed = 0x9E3779B97F4A7C15ULL * (c->index + 1), busy = 0, ncpl = 0;
	uint32_t nlb = g_io_nbytes >> c->ctrlr->lbads, outstanding = 0;

	pin(c->cpu);
	for (;;) {
		uint64_t t0 = __rdtsc();
		int stop = atomic_load_explicit(&g_stop, memory_order_relaxed);
		uint32_t nsub = 0, n;

		while (!stop && outstanding < (uint32_t)g_qdepth) {
			struct nvme_request *req = nvme_request_alloc(c->qp.rpool);
			struct nvme_command cmd = {0};
			uint64_t slba = random_slba(c, &seed);

			cmd.opc = 0x02;
			cmd.cid = req->cid;
			cmd.nsid = 1;
			cmd.prp1 = c->buf_iova + (uint64_t)(req->cid % g_qdepth) * g_io_nbytes;
			cmd.cdw10 = (uint32_t)slba;
			cmd.cdw11 = (uint32_t)(slba >> 32);
			cmd.cdw12 = nlb - 1;
			nvme_qpair_enqueue(&c->qp, &cmd);
			outstanding += 1;
			nsub += 1;
		}
		if (nsub) {
			sqdb_update(&c->qp);
		}
		n = cq_reap(&c->qp, direct_cpl, c);
		outstanding -= n;
		ncpl += n;
		if (n || nsub) {
			busy += __rdtsc() - t0;
			tl_passes += 1;
			tl_entries += n;
			atomic_store_explicit(&c->ncpl, ncpl, memory_order_relaxed);
			atomic_store_explicit(&c->busy, busy, memory_order_relaxed);
			while (__rdtsc() - t0 < g_pace_tsc) {
			}
		}
		if (stop && !outstanding) {
			break;
		}
	}
	stats_publish();
	return NULL;
}

static void *
mclient_run(void *arg)
{
	struct client *c = arg;
	uint64_t seed = 0x9E3779B97F4A7C15ULL * (c->index + 1), tail = 0, chead = 0;
	uint32_t nlb = g_io_nbytes >> c->ctrlr->lbads;

	pin(c->cpu);
	for (;;) {
		int stop = atomic_load_explicit(&g_stop, memory_order_relaxed);
		uint64_t ctail;

		while (!stop && (tail - chead < (uint64_t)g_qdepth)) {
			struct mreq *r = &c->req->slots[tail % SLOTS];

			*r = (struct mreq){
				.tag = (uint16_t)(tail % g_qdepth),
				.opc = 0x02,
				.nsid = 1,
				.slba = random_slba(c, &seed),
				.nlb = nlb,
				.region = 0,
				.gen = 1,
				.nbytes = g_io_nbytes,
				.offset = (tail % g_qdepth) * g_io_nbytes,
			};
			tail += 1;
		}
		atomic_store_explicit(&c->req->tail, tail, memory_order_release);
		ctail = atomic_load_explicit(&c->cpl->tail, memory_order_acquire);
		for (; chead < ctail; ++chead) {
			if (c->cpl->slots[chead % SLOTS].status) {
				atomic_fetch_add_explicit(&c->nerr, 1, memory_order_relaxed);
			}
		}
		atomic_store_explicit(&c->cpl->head, chead, memory_order_release);
		atomic_store_explicit(&c->ncpl, chead, memory_order_relaxed);
		if (stop && chead == tail) {
			atomic_store_explicit(&c->drained, 1, memory_order_release);
			break;
		}
	}
	return NULL;
}

/// What the server keeps per client
struct sclient {
	struct client *c;
	struct server srv;
	uint64_t rhead, ctail;
};

static void
mediated_cpl(void *arg, const struct nvme_completion *cpl)
{
	struct sclient *s = arg;
	struct server *srv = &s->srv;
	struct cplring *ring = s->c->cpl;

	while (s->ctail - atomic_load_explicit(&ring->head, memory_order_acquire) >= SLOTS) {
	}
	ring->slots[s->ctail % SLOTS] =
		(struct mcpl){.tag = srv->cid_tag[cpl->cid], .status = (cpl->status >> 1) & 0x7FF};
	s->ctail += 1;
	srv->g.regions[srv->cid_region[cpl->cid]].inflight -= 1;
	srv->free_cids[srv->nfree++] = cpl->cid;
}

static void
sclient_init(struct sclient *s, struct client *c)
{
	struct server *srv = &s->srv;

	memset(s, 0, sizeof(*s));
	s->c = c;
	srv->prplists = c->qp.rpool->prps;
	srv->prplists_iova = c->qp.rpool->reqs[0].prp_addr;
	srv->g.opc_allowed[0] = (1ULL << 0x00) | (1ULL << 0x01) | (1ULL << 0x02);
	srv->g.nsid = 1;
	srv->g.lbads = c->ctrlr->lbads;
	srv->g.nlba = c->ctrlr->nlba;
	srv->g.nregions = 1;
	srv->g.regions[0] = (struct region){
		.iova = c->buf_iova, .nbytes = (uint64_t)g_qdepth * g_io_nbytes, .gen = 1};
	for (int i = 0; i < c->qp.depth - 1; ++i) {
		srv->free_cids[srv->nfree++] = (uint16_t)i;
	}
}

static uint32_t
sclient_step(struct sclient *s)
{
	struct client *c = s->c;
	struct server *srv = &s->srv;
	uint64_t rtail = atomic_load_explicit(&c->req->tail, memory_order_acquire);
	uint32_t nsub = 0, n;

	while ((s->rhead < rtail) && srv->nfree) {
		uint16_t cid = srv->free_cids[srv->nfree - 1];
		struct mreq r;
		struct sqe sqe;
		int status;

		memcpy(&r, &c->req->slots[s->rhead % SLOTS], sizeof(r));
		s->rhead += 1;
		status = mediate(srv, &r, cid, &sqe);
		if (status) {
			while (s->ctail -
				       atomic_load_explicit(&c->cpl->head, memory_order_acquire) >=
			       SLOTS) {
			}
			c->cpl->slots[s->ctail % SLOTS] =
				(struct mcpl){.tag = r.tag, .status = (uint16_t)status};
			s->ctail += 1;
			continue;
		}
		srv->nfree -= 1;
		srv->cid_tag[cid] = r.tag;
		srv->cid_region[cid] = r.region;
		srv->g.regions[r.region].inflight += 1;
		sq_put(&c->qp, &sqe);
		nsub += 1;
	}
	atomic_store_explicit(&c->req->head, s->rhead, memory_order_release);
	if (nsub) {
		sqdb_update(&c->qp);
	}
	n = cq_reap(&c->qp, mediated_cpl, s);
	if (n || nsub) {
		atomic_store_explicit(&c->cpl->tail, s->ctail, memory_order_release);
	}
	tl_entries += n;
	return n + nsub;
}

static void *
server_run(void *arg)
{
	struct sclient *ss = calloc(g_nclients, sizeof(*ss));
	uint64_t busy = 0;

	pin(*(int *)arg);
	for (int i = 0; i < g_nclients; ++i) {
		sclient_init(&ss[i], &g_clients[i]);
	}
	for (;;) {
		uint64_t t0 = __rdtsc();
		uint32_t work = 0;
		int drained = 1;

		for (int i = 0; i < g_nclients; ++i) {
			work += sclient_step(&ss[i]);
		}
		if (work) {
			busy += __rdtsc() - t0;
			tl_passes += 1;
			atomic_store_explicit(&g_server_busy, busy, memory_order_relaxed);
			while (__rdtsc() - t0 < g_pace_tsc) {
			}
		}
		for (int i = 0; i < g_nclients; ++i) {
			drained &=
				atomic_load_explicit(&g_clients[i].drained, memory_order_acquire);
		}
		if (drained) {
			break;
		}
	}
	free(ss);
	stats_publish();
	return NULL;
}

static uint64_t
sum_ncpl(void)
{
	uint64_t n = 0;

	for (int i = 0; i < g_nclients; ++i) {
		n += atomic_load_explicit(&g_clients[i].ncpl, memory_order_relaxed);
	}
	return n;
}

static uint64_t
sum_client_busy(void)
{
	uint64_t n = 0;

	for (int i = 0; i < g_nclients; ++i) {
		n += atomic_load_explicit(&g_clients[i].busy, memory_order_relaxed);
	}
	return n;
}

static int
aspace_setup(void)
{
	int err;

	err = upcie_aspace_open(
		&g_aspace, &(struct upcie_aspace_opts){.kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD});
	if (err) {
		fprintf(stderr, "FAILED: upcie_aspace_open(IOMMUFD); err(%d)\n", err);
	}
	return err;
}

static void
ctrlrs_close(int nctrlrs)
{
	int keep = 0;

	for (int i = 0; i < nctrlrs; ++i) {
		ctrlr_close(&g_ctrlrs[i]);
		keep |= g_ctrlrs[i].keep;
	}
	if (!keep) {
		upcie_aspace_close(&g_aspace);
	}
}

static void
pr_ctrlrs(int nctrlrs)
{
	printf("  controllers:\n");
	for (int i = 0; i < nctrlrs; ++i) {
		const struct ctrlr *c = &g_ctrlrs[i];

		printf("  - {bdf: '%s', nlba: %" PRIu64 ", nuse: %" PRIu64 ", lbads: %u, "
		       "celsius_before: %d, celsius_after: %d}\n",
		       c->bdf, c->nlba, c->nuse, c->lbads, c->celsius[0], c->celsius[1]);
	}
}

static int
do_format(const struct args *args)
{
	int err = 0, n = 0;

	err = aspace_setup();
	if (err) {
		return err;
	}
	printf("xnvme_perf_mediate_format:\n");
	printf("  controllers:\n");
	for (; n < args->nbdfs && !err; ++n) {
		struct ctrlr *ctrlr = &g_ctrlrs[n];

		err = ctrlr_open(ctrlr, args->bdfs[n]);
		if (!err) {
			err = ns_identify(ctrlr);
		}
		if (!err) {
			err = ns_format(ctrlr);
			printf("  - {bdf: '%s', flbas: 0x%x, dps: 0x%x, err: %d}\n", ctrlr->bdf,
			       ctrlr->flbas, ctrlr->dps, err);
		}
	}
	ctrlrs_close(n);
	return err;
}

/**
 * Fill args from the command line: the comma-separated PCI addresses of the uri, and the CPUs of
 * --cpulist, of which in mediate mode the first runs the server
 */
static int
args_from_cli(struct xnvme_cli *cli, int mediated, struct args *args)
{
	int ncpus = cli->args.ncpus, first = mediated ? 1 : 0;
	char *save = NULL;

	*args = (struct args){
		.mediated = mediated,
		.qdepth = cli->given[XNVME_CLI_OPT_QDEPTH] ? (int)cli->args.qdepth : 32,
		.seconds = cli->given[XNVME_CLI_OPT_RUNTIME] ? (int)cli->args.runtime : 3,
		.iosize = cli->given[XNVME_CLI_OPT_IOSIZE] ? (uint32_t)cli->args.iosize : 4096,
		.pace_ns = cli->args.pace_ns,
	};

	if (snprintf(args->uris, sizeof(args->uris), "%s", cli->args.uri) >=
	    (int)sizeof(args->uris)) {
		xnvme_cli_perr("Error: the uri is too long", -EINVAL);
		return -EINVAL;
	}
	for (char *bdf = strtok_r(args->uris, ",", &save); bdf; bdf = strtok_r(NULL, ",", &save)) {
		if (args->nbdfs == MAX_CTRLRS) {
			xnvme_cli_perr("Error: the uri names more than 4 controllers", -EINVAL);
			return -EINVAL;
		}
		args->bdfs[args->nbdfs++] = bdf;
	}
	if (!args->nbdfs) {
		xnvme_cli_perr("Error: the uri names no controller", -EINVAL);
		return -EINVAL;
	}

	if (!cli->given[XNVME_CLI_OPT_CPULIST]) {
		ncpus = 0;
	}
	if (mediated && (ncpus == 1)) {
		xnvme_cli_perr("Error: --cpulist names the server's CPU and no client's", -EINVAL);
		return -EINVAL;
	}
	args->server_cpu = (mediated && ncpus) ? cli->args.cpus[0] : 0;
	args->nclients = ncpus > first ? ncpus - first : 1;
	if (args->nclients > MAX_CLIENTS) {
		xnvme_cli_perr("Error: --cpulist names more than 16 clients", -EINVAL);
		return -EINVAL;
	}
	for (int i = 0; i < args->nclients; ++i) {
		args->client_cpus[i] = ncpus > first ? cli->args.cpus[first + i] : 1;
	}

	if ((args->qdepth < 1) || (args->qdepth > CREDITS) || (args->seconds < 1) ||
	    (args->iosize < 512) || (args->iosize > MDTS) || (args->iosize % 512)) {
		xnvme_cli_perr("Error: --qdepth 1 to 512, --runtime of 1 or more, and --iosize a "
			       "multiple of 512 up to 524288",
			       -EINVAL);
		return -EINVAL;
	}

	return 0;
}

static int
clients_setup(const struct args *args)
{
	for (int i = 0; i < g_nclients; ++i) {
		struct client *c = &g_clients[i];
		struct ctrlr *ctrlr;
		int err;

		c->index = i;
		c->cpu = args->client_cpus[i];
		c->ctrlr = ctrlr = &g_ctrlrs[i % args->nbdfs];
		err = nvme_controller_create_io_qpair(&ctrlr->nvme, &c->qp, NVME_QD, &ctrlr->heap,
						      &c->sq_off, &c->cq_off, &c->prp_off);
		if (err) {
			fprintf(stderr, "FAILED: create_io_qpair(client %d); err(%d)\n", i, err);
			c->ctrlr = NULL;
			return err;
		}
		err = dmamem_heap_alloc_aligned(&ctrlr->heap, (size_t)g_qdepth * g_io_nbytes, 4096,
						&c->buf_off);
		if (err) {
			fprintf(stderr, "FAILED: buffer(client %d); err(%d)\n", i, err);
			return err;
		}
		c->buf_iova = dmamem_heap_at_iova(&ctrlr->heap, c->buf_off);
		c->req = aligned_alloc(64, sizeof(*c->req));
		c->cpl = aligned_alloc(64, sizeof(*c->cpl));
		if (!c->req || !c->cpl) {
			return -ENOMEM;
		}
		memset(c->req, 0, sizeof(*c->req));
		memset(c->cpl, 0, sizeof(*c->cpl));
	}
	return 0;
}

static void
clients_teardown(void)
{
	for (int i = 0; i < g_nclients; ++i) {
		struct client *c = &g_clients[i];

		if (c->ctrlr) {
			nvme_controller_delete_io_qpair(&c->ctrlr->nvme, &c->qp, &c->ctrlr->heap,
							c->sq_off, c->cq_off, c->prp_off);
		}
		free(c->req);
		free(c->cpl);
	}
}

static int
run(const struct args *args)
{
	pthread_t threads[MAX_CLIENTS + 1];
	int server_cpu = args->server_cpu, nthreads = 0, nopen = 0, err = 0;
	uint64_t n0, n1, b0, b1, cb0, cb1, tsc0, tsc1, nerr = 0;
	double t0, t1, ns_per_tsc;

	g_nclients = args->nclients;
	g_qdepth = args->qdepth;
	g_io_nbytes = args->iosize;

	err = aspace_setup();
	if (err) {
		return err;
	}
	for (; nopen < args->nbdfs && !err; ++nopen) {
		err = ctrlr_open(&g_ctrlrs[nopen], args->bdfs[nopen]);
		if (!err) {
			err = ns_identify(&g_ctrlrs[nopen]);
		}
		if (!err && ((g_io_nbytes >> g_ctrlrs[nopen].lbads) == 0)) {
			fprintf(stderr, "FAILED: %s: iosize %u is under the LBA size\n",
				args->bdfs[nopen], g_io_nbytes);
			err = -EINVAL;
		}
	}
	if (!err) {
		err = clients_setup(args);
	}
	if (err) {
		goto exit;
	}

	for (int i = 0; i < args->nbdfs; ++i) {
		g_ctrlrs[i].celsius[0] = ctrlr_temperature(&g_ctrlrs[i]);
	}
	if (args->pace_ns) {
		double c0 = now_s();
		uint64_t k0 = __rdtsc();

		usleep(100000);
		g_pace_tsc = (uint64_t)((double)args->pace_ns * 1e-9 * (__rdtsc() - k0) /
					(now_s() - c0));
	}

	if (args->mediated) {
		pthread_create(&threads[nthreads++], NULL, server_run, &server_cpu);
	}
	for (int i = 0; i < g_nclients; ++i) {
		pthread_create(&threads[nthreads++], NULL,
			       args->mediated ? mclient_run : direct_run, &g_clients[i]);
	}
	sleep(1);
	n0 = sum_ncpl();
	b0 = atomic_load(&g_server_busy);
	cb0 = sum_client_busy();
	tsc0 = __rdtsc();
	t0 = now_s();
	sleep(args->seconds);
	n1 = sum_ncpl();
	b1 = atomic_load(&g_server_busy);
	cb1 = sum_client_busy();
	tsc1 = __rdtsc();
	t1 = now_s();
	atomic_store(&g_stop, 1);
	for (int i = 0; i < nthreads; ++i) {
		pthread_join(threads[i], NULL);
	}
	for (int i = 0; i < g_nclients; ++i) {
		nerr += atomic_load(&g_clients[i].nerr);
	}
	for (int i = 0; i < args->nbdfs; ++i) {
		g_ctrlrs[i].celsius[1] = ctrlr_temperature(&g_ctrlrs[i]);
	}

	ns_per_tsc = (t1 - t0) * 1e9 / (tsc1 - tsc0);
	printf("xnvme_perf_mediate:\n");
	printf("  mode: '%s'\n", args->mediated ? "mediate" : "direct");
	printf("  nclients: %d\n", g_nclients);
	printf("  qdepth: %d\n", g_qdepth);
	printf("  nctrlrs: %d\n", args->nbdfs);
	printf("  iosize: %u\n", g_io_nbytes);
	printf("  pace_ns: %" PRIu64 "\n", args->pace_ns);
	printf("  server_cpu: %d\n", args->mediated ? args->server_cpu : -1);
	printf("  client_cpus: [");
	for (int i = 0; i < g_nclients; ++i) {
		printf("%s%d", i ? ", " : "", g_clients[i].cpu);
	}
	printf("]\n");
	printf("  seconds: %.3f\n", t1 - t0);
	printf("  iops: %.0f\n", (n1 - n0) / (t1 - t0));
	printf("  ns_per_io: %.1f\n",
	       (args->mediated ? (b1 - b0) : (cb1 - cb0)) * ns_per_tsc / (n1 - n0));
	printf("  server_busy: %.3f\n", args->mediated ? (double)(b1 - b0) / (tsc1 - tsc0) : 0.0);
	printf("  cpl_per_pass: %.2f\n", g_passes ? (double)g_entries / g_passes : 0.0);
	printf("  db_per_io: %.4f\n", g_entries ? (double)g_ndb / g_entries : 0.0);
	printf("  db_ns: %.1f\n", g_ndb ? g_db_cycles * ns_per_tsc / g_ndb : 0.0);
	printf("  errors: %" PRIu64 "\n", nerr);
	pr_ctrlrs(args->nbdfs);

exit:
	clients_teardown();
	ctrlrs_close(nopen);
	if (err) {
		return err;
	}
	return nerr ? -EIO : 0;
}

static int
sub_direct(struct xnvme_cli *cli)
{
	struct args args;
	int err;

	err = args_from_cli(cli, 0, &args);
	return err ? err : run(&args);
}

static int
sub_mediate(struct xnvme_cli *cli)
{
	struct args args;
	int err;

	err = args_from_cli(cli, 1, &args);
	return err ? err : run(&args);
}

static int
sub_format(struct xnvme_cli *cli)
{
	struct args args;
	int err;

	err = args_from_cli(cli, 0, &args);
	return err ? err : do_format(&args);
}

#define MEDIATE_DESCR                                                                           \
	" Read 4 KiB, or --iosize bytes, at random LBAs of namespace 1 of each controller of "  \
	"the "                                                                                  \
	"uri, a comma-separated list of up to four PCI addresses of controllers on vfio-pci, "  \
	"all "                                                                                  \
	"in one IOAS of one iommufd. Client i uses controller i modulo their number and keeps " \
	"--qdepth reads outstanding, 32 by default. After one second, measure for --runtime "   \
	"seconds, 3 by default, and report the IOPS, the nanoseconds per I/O, the completions " \
	"per "                                                                                  \
	"pass and the doorbell writes per I/O."

static struct xnvme_cli_sub g_subs[] = {
	{
		"direct",
		"Measure clients that submit reads to queue pairs of their own",
		"Each client thread, one per CPU of --cpulist, CPU 1 without it, owns an I/O "
		"queue "
		"pair and submits to it." MEDIATE_DESCR
		" The nanoseconds per I/O are the clients' "
		"time in polling passes that did work. With --pace-ns, each client waits that "
		"long "
		"after such a pass.",
		sub_direct,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_RUNTIME, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_PACE_NS, XNVME_CLI_LOPT},
		},
	},
	{
		"mediate",
		"Measure clients whose reads a server thread checks and submits",
		"A server thread on the first CPU of --cpulist, CPU 0 without it, and a client "
		"thread "
		"on each other CPU, CPU 1 without it. A client places its reads as requests in a "
		"ring, naming its buffer by region, offset and length; the server checks each "
		"request against the client's grant, translates it into a submission on the "
		"client's "
		"I/O queue pair, and turns each completion into one in the client's completion "
		"ring." MEDIATE_DESCR " The nanoseconds per I/O are the server's time in polling "
		"passes that did work, and the server's busy share is that time over the runtime. "
		"With --pace-ns, the server waits that long after such a pass.",
		sub_mediate,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
			{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_CPULIST, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_QDEPTH, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_IOSIZE, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_RUNTIME, XNVME_CLI_LOPT},
			{XNVME_CLI_OPT_PACE_NS, XNVME_CLI_LOPT},
		},
	},
	{
		"format",
		"Erase namespace 1 of each controller, so that reads find deallocated LBAs",
		"Format NVM of namespace 1 of each controller of the uri, a comma-separated list "
		"of "
		"up to four PCI addresses of controllers on vfio-pci, with the namespace's "
		"current "
		"LBA format and protection information and no secure erase. Everything on the "
		"namespaces is lost.",
		sub_format,
		{
			{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},
			{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},
		},
	},
};

static struct xnvme_cli g_cli = {
	.title = "xnvme perf-mediate - benchmarks of NVMe reads mediated by a server",
	.vcs = XNVME_VCS_TAG,
	.descr_short = "Compare NVMe reads submitted by clients with reads a server mediates",
	.descr_long = "",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
