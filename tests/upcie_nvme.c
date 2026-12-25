// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The NVMe driver of the upcie backend, lib/backend/upcie/nvme/, on a controller
 *
 * Each sub-command opens the controller named by the URI with the driver
 * alone, bypassing xnvme_dev_open(), in a uPCIe address space of the kind the
 * kernel driver allows: on vfio-pci, an iommufd with a heap in a memfd where
 * /dev/iommu is usable, else a type1 container with a heap in hugepages; on
 * uio_pci_generic, a heap in hugepages, whose addresses the driver reads from
 * pagemap.
 */
#include <xnvme_be_upcie.h>
#include <dirent.h>
#include <libxnvme.h>
#include <linux/limits.h>

#define HUGEPGSZ (2ULL * 1024 * 1024)
#define PAGESIZE 4096u
/// The IOVA of the heap behind an IOMMU, the default of the backend's
/// XNVME_BE_UPCIE_HOST_IOVA_BASE
#define HOST_IOVA_BASE (4ULL << 30)

struct rt {
	int vfio; ///< Whether the controller is on vfio-pci, through an iommufd or type1
	struct upcie_aspace aspace;
	struct dmamem_heap heap;
	struct nvme_controller ctrlr;
	int aspace_alive, dev_alive, heap_alive, ctrlr_alive;
};

static int
bdf_driver(const char *bdf, char *name, size_t nbytes)
{
	char link[PATH_MAX], target[PATH_MAX];
	const char *base;
	ssize_t len;

	snprintf(link, sizeof(link), "/sys/bus/pci/devices/%s/driver", bdf);
	len = readlink(link, target, sizeof(target) - 1);
	if (len < 0) {
		return -errno;
	}
	target[len] = '\0';
	base = strrchr(target, '/');
	if (snprintf(name, nbytes, "%s", base ? base + 1 : target) >= (int)nbytes) {
		return -ENAMETOOLONG;
	}

	return 0;
}

static void
rt_close(struct rt *rt)
{
	if (rt->ctrlr_alive) {
		nvme_controller_close(&rt->ctrlr, &rt->heap);
	}
	if (rt->heap_alive) {
		dmamem_heap_term(&rt->heap);
	}
	if (rt->dev_alive) {
		upcie_aspace_device_close(&rt->aspace, &rt->ctrlr.dev);
	}
	if (rt->aspace_alive) {
		upcie_aspace_close(&rt->aspace);
	}
}

/**
 * Open the controller at 'bdf' with a heap of 'heap_nbytes', through the driver it is bound to
 */
static int
rt_open(struct rt *rt, const char *bdf, size_t heap_nbytes)
{
	struct upcie_aspace_opts opts = {
		.nbytes = ((heap_nbytes + HUGEPGSZ - 1) / HUGEPGSZ) * HUGEPGSZ,
		.iova_where = UPCIE_ASPACE_IOVA_BASE,
		.iova_base = HOST_IOVA_BASE,
	};
	char driver[64] = {0};
	int err;

	memset(rt, 0, sizeof(*rt));
	upcie_device_init(&rt->ctrlr.dev);

	err = bdf_driver(bdf, driver, sizeof(driver));
	if (err) {
		xnvme_cli_pinf("FAILED: no driver bound to %s; err(%d)", bdf, err);
		return err;
	}
	if (!strcmp(driver, "vfio-pci")) {
		rt->vfio = 1;
		opts.kind = upcie_aspace_kind_auto();
	} else if (!strcmp(driver, "uio_pci_generic")) {
		opts.kind = UPCIE_IPC_ASPACE_KIND_NONE;
	} else {
		xnvme_cli_pinf("FAILED: %s is bound to '%s'", bdf, driver);
		return -ENOTSUP;
	}

	err = upcie_aspace_open(&rt->aspace, &opts);
	if (err) {
		xnvme_cli_pinf("FAILED: upcie_aspace_open(kind(%u)); err(%d)%s", opts.kind, err,
			       rt->vfio ? "" : "; are hugepages reserved?");
		return err;
	}
	rt->aspace_alive = 1;

	err = upcie_aspace_device_open(&rt->aspace, &rt->ctrlr.dev, bdf);
	if (err) {
		xnvme_cli_pinf("FAILED: opening %s through %s; err(%d)", bdf, driver, err);
		return err;
	}
	rt->dev_alive = 1;

	// A type1 container maps the memory when the first device opens
	err = dmamem_heap_init(&rt->heap, &rt->aspace.mem.dmem, 4096);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_heap_init(); err(%d)", err);
		return err;
	}
	rt->heap_alive = 1;

	err = nvme_controller_open(&rt->ctrlr, &rt->heap);
	if (err) {
		xnvme_cli_pinf("FAILED: nvme_controller_open(%s); err(%d)", bdf, err);
		return err;
	}
	rt->ctrlr_alive = 1;

	xnvme_cli_pinf("opened %s through %s, address space kind(%u)", bdf, driver,
		       rt->aspace.kind);

	return 0;
}

static uint32_t
cli_nsid(struct xnvme_cli *cli)
{
	return cli->given[XNVME_CLI_OPT_DEV_NSID] ? cli->args.dev_nsid : 1;
}

/**
 * What a client holds: its own mappings and what it built from them
 */
struct view {
	void *heap_base;
	size_t heap_nbytes;
	void *bar0;
	size_t bar0_nbytes;
	struct dmamem dmem;
	int dmem_alive;
};

static void
view_term(struct view *v)
{
	if (v->dmem_alive) {
		dmamem_destroy(&v->dmem);
	}
	if (v->bar0 && (v->bar0 != MAP_FAILED)) {
		munmap(v->bar0, v->bar0_nbytes);
	}
	if (v->heap_base && (v->heap_base != MAP_FAILED)) {
		munmap(v->heap_base, v->heap_nbytes);
	}
}

/**
 * Map the heap and BAR0 a second time, and check BAR0 against the controller's base
 */
static int
view_init(struct view *v, int heap_fd, size_t heap_nbytes, int bar0_fd, size_t bar0_nbytes,
	  const struct nvme_controller_base *base, uint64_t desc_offset)
{
	const struct hostmem_shared_desc *desc;
	int err;

	v->heap_nbytes = heap_nbytes;
	v->heap_base = mmap(NULL, heap_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, heap_fd, 0);
	if (v->heap_base == MAP_FAILED) {
		xnvme_cli_pinf("FAILED: mmap(heap); errno(%d)", errno);
		return -errno;
	}

	desc = (const struct hostmem_shared_desc *)((char *)v->heap_base + desc_offset);
	err = dmamem_from_shared_hostmem(&v->dmem, v->heap_base, desc, 0);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_from_shared_hostmem(); err(%d)", err);
		return err;
	}
	v->dmem_alive = 1;

	v->bar0_nbytes = bar0_nbytes;
	v->bar0 = mmap(NULL, bar0_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, bar0_fd, 0);
	if (v->bar0 == MAP_FAILED) {
		xnvme_cli_pinf("FAILED: mmap(BAR0); errno(%d)", errno);
		return -errno;
	}

	if (base->cap != nvme_mmio_cap_read(v->bar0)) {
		xnvme_cli_pinf("FAILED: base cap(0x%" PRIx64 ") is not what BAR0 reads",
			       base->cap);
		return -EINVAL;
	}
	if (!nvme_reg_cc_get_en(base->cc) || !base->timeout_ms || !base->admin_timeout_ms) {
		xnvme_cli_pinf("FAILED: base cc(0x%x) timeout_ms(%u) admin_timeout_ms(%u)",
			       base->cc, base->timeout_ms, base->admin_timeout_ms);
		return -EINVAL;
	}

	return 0;
}

/**
 * A queue pair from an allocation: memory by offset, doorbells from this BAR0 mapping
 *
 * The PRP scratch must match nvme_request_pool_init_prps(): one 4 KiB page per request.
 */
static int
view_qpair(struct view *v, const struct nvme_ioqpair *allocation, struct nvme_qpair *qpair)
{
	char *base = v->heap_base;
	int dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(v->bar0));

	if (!allocation->qid || (allocation->sq_offset >= v->heap_nbytes) ||
	    (allocation->cq_offset >= v->heap_nbytes) ||
	    (allocation->prp_offset >= v->heap_nbytes)) {
		return -ERANGE;
	}

	memset(qpair, 0, sizeof(*qpair));
	qpair->qid = allocation->qid;
	qpair->depth = allocation->depth;
	qpair->sq = base + allocation->sq_offset;
	qpair->cq = base + allocation->cq_offset;
	qpair->sqdb = (char *)v->bar0 + 0x1000 + ((2 * allocation->qid) << (2 + dstrd));
	qpair->cqdb = (char *)v->bar0 + 0x1000 + ((2 * allocation->qid + 1) << (2 + dstrd));
	qpair->tail_last_written = UINT16_MAX;
	qpair->phase = 1;

	qpair->rpool = calloc(1, sizeof(*qpair->rpool));
	if (!qpair->rpool) {
		return -errno;
	}
	nvme_request_pool_init(qpair->rpool);

	qpair->rpool->prps = base + allocation->prp_offset;
	for (uint16_t i = 0; i < NVME_REQUEST_POOL_LEN; ++i) {
		void *prp = base + allocation->prp_offset + ((size_t)i * 4096);

		qpair->rpool->reqs[i].prp = prp;
		qpair->rpool->reqs[i].prp_addr = dmamem_va_to_iova(&v->dmem, prp);
	}

	return 0;
}

/**
 * Rebuild a queue pair from the controller's base and a description of the heap
 *
 * The description is left in the heap, and the queue pair is rebuilt over a
 * second mapping of the heap and of BAR0, which take their addresses from the
 * description rather than from pagemap, as an unprivileged client must. Fails
 * when the rebuilt queue rings another doorbell, compared as BAR0 offsets, or
 * resolves to other device addresses, or when a read of LBA 0 through it fails.
 */
static int
test_rebuild(struct xnvme_cli *cli)
{
	struct rt rt;
	struct view view = {0};
	struct nvme_ioqpair allocation = {0};
	struct nvme_qpair qpair = {0}, rebuilt = {0};
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	struct hostmem_shared_desc *desc;
	size_t sq_off = 0, cq_off = 0, prp_off = 0, payload_off = 0, desc_off = 0;
	int qpair_alive = 0, payload_alive = 0, desc_alive = 0;
	void *payload;
	int err;

	err = rt_open(&rt, cli->args.uri, 64ULL * 1024 * 1024);
	if (err) {
		goto exit;
	}

	err = dmamem_heap_alloc(&rt.heap,
				rt.vfio ? sizeof(*desc)
					: hostmem_shared_desc_nbytes(rt.aspace.mem.hp.nphys),
				&desc_off);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_heap_alloc(desc); err(%d)", err);
		goto exit;
	}
	desc_alive = 1;
	desc = dmamem_heap_at_va(&rt.heap, desc_off);
	err = rt.vfio ? hostmem_shared_desc_fill_arithmetic(desc, rt.aspace.mem.dmem.size,
							    rt.aspace.mem.dmem.base_iova)
		      : hostmem_shared_desc_fill(desc, &rt.aspace.mem.hp);
	if (err) {
		xnvme_cli_pinf("FAILED: describing the heap; err(%d)", err);
		goto exit;
	}

	err = nvme_controller_create_io_qpair(&rt.ctrlr, &qpair, 64, &rt.heap, &sq_off, &cq_off,
					      &prp_off);
	if (err) {
		xnvme_cli_pinf("FAILED: nvme_controller_create_io_qpair(); err(%d)", err);
		goto exit;
	}
	qpair_alive = 1;

	allocation.sq_offset = sq_off;
	allocation.cq_offset = cq_off;
	allocation.prp_offset = prp_off;
	allocation.qid = qpair.qid;
	allocation.depth = qpair.depth;

	// The memfd of an iommufd's memory, else the hugepage under it
	err = view_init(&view,
			(rt.aspace.kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) ? rt.aspace.mem.dmem.fd
									  : rt.aspace.mem.hp.fd,
			rt.aspace.mem.dmem.size,
			rt.vfio ? rt.ctrlr.dev.device_fd : rt.ctrlr.dev.func.bars[0].fd,
			rt.ctrlr.dev.func.bars[0].size, &rt.ctrlr.base, desc_off);
	if (err) {
		goto exit;
	}

	err = view_qpair(&view, &allocation, &rebuilt);
	if (err) {
		xnvme_cli_pinf("FAILED: rebuilding the queue pair; err(%d)", err);
		goto exit;
	}

	if (((char *)rebuilt.sqdb - (char *)view.bar0) !=
		    ((char *)qpair.sqdb - (char *)rt.ctrlr.dev.func.bars[0].region) ||
	    ((char *)rebuilt.cqdb - (char *)view.bar0) !=
		    ((char *)qpair.cqdb - (char *)rt.ctrlr.dev.func.bars[0].region)) {
		xnvme_cli_pinf("FAILED: the rebuilt queue rings a different doorbell");
		err = -EIO;
		goto exit;
	}
	if (dmamem_va_to_iova(&view.dmem, rebuilt.sq) != dmamem_heap_at_iova(&rt.heap, sq_off)) {
		xnvme_cli_pinf("FAILED: the rebuilt queue resolves to different memory");
		err = -EIO;
		goto exit;
	}

	err = dmamem_heap_alloc_aligned(&rt.heap, PAGESIZE, PAGESIZE, &payload_off);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_heap_alloc_aligned(payload); err(%d)", err);
		goto exit;
	}
	payload_alive = 1;
	payload = (char *)view.heap_base + payload_off;
	memset(payload, 0, PAGESIZE);

	cmd.opc = 0x2;
	cmd.nsid = cli_nsid(cli);
	cmd.prp1 = dmamem_va_to_iova(&view.dmem, payload);

	err = nvme_qpair_submit_sync(&rebuilt, &cmd, rt.ctrlr.base.timeout_ms, &cpl);
	if (err) {
		xnvme_cli_pinf("FAILED: nvme_qpair_submit_sync(); err(%d)", err);
		goto exit;
	}
	if ((cpl.status >> 1) & 0x7FF) {
		xnvme_cli_pinf("FAILED: read; status(0x%x)", cpl.status);
		err = -EIO;
		goto exit;
	}

	xnvme_cli_pinf("read LBA 0 through the rebuilt queue pair");

exit:
	if (rebuilt.rpool) {
		free(rebuilt.rpool);
	}
	view_term(&view);
	if (payload_alive) {
		dmamem_heap_free(&rt.heap, payload_off);
	}
	if (qpair_alive) {
		nvme_controller_delete_io_qpair(&rt.ctrlr, &qpair, &rt.heap, sq_off, cq_off,
						prp_off);
	}
	if (desc_alive) {
		dmamem_heap_free(&rt.heap, desc_off);
	}
	rt_close(&rt);

	return err;
}

static int
wait_for_cpl(volatile struct nvme_completion *cqe, uint16_t phase, uint32_t timeout_ms)
{
	for (uint32_t i = 0; i < timeout_ms; ++i) {
		if ((cqe->status & 0x1) == phase) {
			return 0;
		}
		usleep(1000);
	}

	return -EAGAIN;
}

/**
 * An I/O queue pair whose completion queue is at a caller-supplied address
 *
 * The completion queue is a second heap buffer, standing in for device memory.
 * Fails when a completion lands in the queue pair's own completion queue rather
 * than the caller's buffer, or when nvme_qpair_reap_cpl() reaps a completion
 * before it is copied into the queue pair's own completion queue.
 */
static int
test_cq_iova(struct xnvme_cli *cli)
{
	const int nrounds = 3;
	struct rt rt;
	struct nvme_qpair ioq = {0};
	struct nvme_completion *cq_alt, *cq;
	size_t sq_off = 0, cq_off = 0, prp_off = 0, cq_alt_off = 0, buf_off = 0;
	int ioq_alive = 0, cq_alt_alive = 0, buf_alive = 0;
	int err;

	err = rt_open(&rt, cli->args.uri, 16ULL * 1024 * 1024);
	if (err) {
		goto exit;
	}

	err = dmamem_heap_alloc_aligned(&rt.heap, PAGESIZE, PAGESIZE, &cq_alt_off);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_heap_alloc_aligned(cq_alt); err(%d)", err);
		goto exit;
	}
	cq_alt_alive = 1;
	cq_alt = dmamem_heap_at_va(&rt.heap, cq_alt_off);
	memset(cq_alt, 0, PAGESIZE);

	err = nvme_controller_create_io_qpair_cq_iova(&rt.ctrlr, &ioq, 32, &rt.heap, &sq_off,
						      &cq_off, &prp_off,
						      dmamem_heap_at_iova(&rt.heap, cq_alt_off));
	if (err) {
		xnvme_cli_pinf("FAILED: nvme_controller_create_io_qpair_cq_iova(); err(%d)", err);
		goto exit;
	}
	ioq_alive = 1;
	cq = ioq.cq;

	err = dmamem_heap_alloc_aligned(&rt.heap, PAGESIZE, PAGESIZE, &buf_off);
	if (err) {
		xnvme_cli_pinf("FAILED: dmamem_heap_alloc_aligned(buf); err(%d)", err);
		goto exit;
	}
	buf_alive = 1;

	for (int round = 0; round < nrounds; ++round) {
		struct nvme_command cmd = {0};
		struct nvme_completion cpl = {0};

		cmd.opc = 0x2;
		cmd.cid = round + 1;
		cmd.nsid = cli_nsid(cli);
		cmd.prp1 = dmamem_heap_at_iova(&rt.heap, buf_off);

		err = nvme_qpair_enqueue(&ioq, &cmd);
		if (err) {
			xnvme_cli_pinf("FAILED: nvme_qpair_enqueue(); err(%d)", err);
			goto exit;
		}
		nvme_qpair_sqdb_update(&ioq);

		err = wait_for_cpl(&cq_alt[round], 1, rt.ctrlr.base.timeout_ms);
		if (err) {
			xnvme_cli_pinf("FAILED: no completion at cq_iova[%d]", round);
			goto exit;
		}
		if (cq[round].status & 0x1) {
			xnvme_cli_pinf("FAILED: the completion landed in qp->cq[%d]", round);
			err = -EIO;
			goto exit;
		}

		err = nvme_qpair_reap_cpl(&ioq, 1, &cpl);
		if (err != -EAGAIN) {
			xnvme_cli_pinf("FAILED: reaped before the copy; err(%d)", err);
			err = err ? err : -EIO;
			goto exit;
		}

		cq[round] = cq_alt[round];

		err = nvme_qpair_reap_cpl(&ioq, rt.ctrlr.base.timeout_ms, &cpl);
		if (err) {
			xnvme_cli_pinf("FAILED: nvme_qpair_reap_cpl(); err(%d)", err);
			goto exit;
		}
		if (cpl.cid != round + 1) {
			xnvme_cli_pinf("FAILED: cid(%u) expected(%d)", cpl.cid, round + 1);
			err = -EIO;
			goto exit;
		}
		if ((cpl.status >> 1) & 0x7FF) {
			xnvme_cli_pinf("FAILED: read; status(0x%x)", cpl.status);
			err = -EIO;
			goto exit;
		}
	}

	xnvme_cli_pinf("%d completions arrived at cq_iova, none in qp->cq", nrounds);

exit:
	if (buf_alive) {
		dmamem_heap_free(&rt.heap, buf_off);
	}
	if (ioq_alive &&
	    nvme_controller_delete_io_qpair(&rt.ctrlr, &ioq, &rt.heap, sq_off, cq_off, prp_off)) {
		xnvme_cli_pinf("FAILED: nvme_controller_delete_io_qpair()");
		err = err ? err : -EIO;
	}
	if (cq_alt_alive) {
		dmamem_heap_free(&rt.heap, cq_alt_off);
	}
	rt_close(&rt);

	return err;
}

#define NQPAIRS_MAX 128

/**
 * I/O queue pairs up to the controller's allocation
 *
 * nvme_controller_open() sends Set Features Number of Queues. The counts kept
 * in the controller's base must equal what Get Features Number of Queues
 * reports, exactly min(nsqa, ncqa) queue pairs are created, and the next one
 * fails with -ENOMEM.
 */
static int
test_nqueues(struct xnvme_cli *cli)
{
	static struct {
		struct nvme_qpair qp;
		size_t sq_off, cq_off, prp_off;
	} held[NQPAIRS_MAX + 1];
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	uint32_t nsqa, ncqa, nqpairs, created = 0;
	struct rt rt;
	int err;

	// A queue pair takes 4 MiB of PRP scratch for its request pool, the admin queue pair one
	// more
	err = rt_open(&rt, cli->args.uri, ((NQPAIRS_MAX + 2) * 2 + 8) * HUGEPGSZ);
	if (err) {
		goto exit;
	}

	cmd.opc = 0xA;   ///< Get Features
	cmd.cdw10 = 0x7; ///< Number of Queues, current value
	err = nvme_qpair_submit_sync(&rt.ctrlr.aq, &cmd, rt.ctrlr.base.admin_timeout_ms, &cpl);
	if (err) {
		xnvme_cli_pinf("FAILED: Get Features Number of Queues; err(%d)", err);
		goto exit;
	}
	nsqa = (cpl.cdw0 & 0xFFFF) + 1;
	ncqa = (cpl.cdw0 >> 16) + 1;
	xnvme_cli_pinf("nsqa(%u) ncqa(%u) kept(%u, %u)", nsqa, ncqa, rt.ctrlr.base.nsqa,
		       rt.ctrlr.base.ncqa);

	if (rt.ctrlr.base.nsqa != nsqa || rt.ctrlr.base.ncqa != ncqa) {
		xnvme_cli_pinf("FAILED: the base keeps (%u, %u), Get Features gives (%u, %u)",
			       rt.ctrlr.base.nsqa, rt.ctrlr.base.ncqa, nsqa, ncqa);
		err = -EIO;
		goto exit;
	}

	nqpairs = nsqa < ncqa ? nsqa : ncqa;
	if (nqpairs > NQPAIRS_MAX) {
		xnvme_cli_pinf(
			"SKIPPED: %u queue pairs allocated, more than the %d this heap holds",
			nqpairs, NQPAIRS_MAX);
		goto exit;
	}

	for (uint32_t i = 0; i <= nqpairs; ++i) {
		err = nvme_controller_create_io_qpair(&rt.ctrlr, &held[i].qp, 2, &rt.heap,
						      &held[i].sq_off, &held[i].cq_off,
						      &held[i].prp_off);
		if (err) {
			break;
		}
		created++;
	}

	if (!err) {
		xnvme_cli_pinf("FAILED: created %u queue pairs, %u allocated", created, nqpairs);
		err = -EIO;
	} else if (created != nqpairs || err != -ENOMEM) {
		xnvme_cli_pinf("FAILED: created %u of %u queue pairs, then err(%d), not -ENOMEM",
			       created, nqpairs, err);
		err = -EIO;
	} else {
		xnvme_cli_pinf("created %u queue pairs, then -ENOMEM", created);
		err = 0;
	}

	for (uint32_t i = 0; i < created; ++i) {
		if (nvme_controller_delete_io_qpair(&rt.ctrlr, &held[i].qp, &rt.heap,
						    held[i].sq_off, held[i].cq_off,
						    held[i].prp_off)) {
			xnvme_cli_pinf("FAILED: nvme_controller_delete_io_qpair(%u)", i);
			err = err ? err : -EIO;
		}
	}

exit:
	rt_close(&rt);

	return err;
}

/**
 * The size of an LBA of namespace 'nsid', from Identify Namespace
 */
static int
lba_nbytes(struct rt *rt, uint32_t nsid, uint32_t *nbytes)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	size_t off = 0;
	uint8_t *idfy;
	int err;

	err = dmamem_heap_alloc_aligned(&rt->heap, PAGESIZE, PAGESIZE, &off);
	if (err) {
		return err;
	}
	idfy = dmamem_heap_at_va(&rt->heap, off);
	memset(idfy, 0, PAGESIZE);

	cmd.opc = 0x6;
	cmd.nsid = nsid;
	cmd.prp1 = dmamem_heap_at_iova(&rt->heap, off);
	cmd.cdw10 = 0x0;

	err = nvme_qpair_submit_sync(&rt->ctrlr.aq, &cmd, rt->ctrlr.base.admin_timeout_ms, &cpl);
	if (!err && ((cpl.status >> 1) & 0x7FF)) {
		err = -EIO;
	}
	if (!err) {
		uint8_t flbas = idfy[26];
		uint8_t lbaf = (flbas & 0xF) | ((flbas >> 1) & 0x30);
		uint8_t lbads = idfy[128 + 4 * lbaf + 2];

		*nbytes = 1u << lbads;
	}
	dmamem_heap_free(&rt->heap, off);

	return err;
}

static int
read_lbas(struct rt *rt, struct nvme_qpair *ioq, uint32_t nsid, uint32_t lba_nbytes, void *dbuf,
	  size_t nbytes, uint64_t slba)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_request *req = nvme_request_alloc(ioq->rpool);
	uint64_t nlb = nbytes / lba_nbytes;
	int err;

	if (!req) {
		return -errno;
	}

	cmd.cid = req->cid;
	cmd.nsid = nsid;
	cmd.opc = 0x2;
	cmd.cdw10 = (uint32_t)(slba & 0xFFFFFFFF);
	cmd.cdw11 = (uint32_t)(slba >> 32);
	cmd.cdw12 = (uint32_t)(nlb - 1);
	err = nvme_request_prep_command_prps_contig(req, &rt->aspace.mem.dmem, dbuf, nbytes, &cmd);
	if (err) {
		nvme_request_free(ioq->rpool, req->cid);
		return err;
	}

	nvme_qpair_enqueue(ioq, &cmd);
	nvme_qpair_sqdb_update(ioq);
	err = nvme_qpair_reap_cpl(ioq, rt->ctrlr.base.timeout_ms, &cpl);
	if (err) {
		return err;
	}
	nvme_request_free(ioq->rpool, cpl.cid);

	return ((cpl.status >> 1) & 0x7FF) ? -EIO : 0;
}

/**
 * Reads into a buffer at a sub-page offset, as nvme_request_prep_command_prps_contig() describes
 * it
 *
 * Only PRP1 carries the offset; the page count and every entry past PRP1 follow
 * from the page floor, so buffers whose offset pushes the transfer across a page
 * boundary are the cases that matter. Each case reads the same LBAs into a
 * page-aligned buffer and into a buffer at the offset, filled beforehand with
 * two different bytes, so a read that lands elsewhere leaves a difference
 * whatever the LBAs hold. The bytes around the offset buffer must be left as
 * they were. Read-only: the namespace is never written.
 */
static int
test_read_offset(struct xnvme_cli *cli)
{
	const struct {
		uint64_t page_off;
		size_t npages;
	} cases[] = {
		{0, 2},    ///< Aligned, spanning two pages
		{512, 1},  ///< One page of data, pushed onto a second page
		{512, 2},  ///< Three pages: PRP1, then two entries of a list
		{2048, 2}, ///< Mid-page, spanning three pages
		{3584, 2}, ///< PRP1 carries 512 bytes, the rest page-aligned
	};
	const size_t span = 8u * PAGESIZE;
	const uint64_t slba = 0;
	uint32_t nsid = cli_nsid(cli);
	struct nvme_qpair ioq = {0};
	size_t sq_off = 0, cq_off = 0, prp_off = 0, aligned_off = 0, offbuf_off = 0;
	int ioq_alive = 0, bufs_alive = 0, nfailed = 0;
	uint8_t *aligned, *offbuf;
	uint32_t lbasz = 0;
	struct rt rt;
	int err;

	err = rt_open(&rt, cli->args.uri, 16ULL * 1024 * 1024);
	if (err) {
		goto exit;
	}
	err = lba_nbytes(&rt, nsid, &lbasz);
	if (err) {
		xnvme_cli_pinf("FAILED: Identify Namespace(%u); err(%d)", nsid, err);
		goto exit;
	}

	err = nvme_controller_create_io_qpair(&rt.ctrlr, &ioq, 32, &rt.heap, &sq_off, &cq_off,
					      &prp_off);
	if (err) {
		xnvme_cli_pinf("FAILED: nvme_controller_create_io_qpair(); err(%d)", err);
		goto exit;
	}
	ioq_alive = 1;

	if (dmamem_heap_alloc_aligned(&rt.heap, span, PAGESIZE, &aligned_off) ||
	    dmamem_heap_alloc_aligned(&rt.heap, span, PAGESIZE, &offbuf_off)) {
		xnvme_cli_pinf("FAILED: dmamem_heap_alloc_aligned()");
		err = -ENOMEM;
		goto exit;
	}
	bufs_alive = 1;
	aligned = dmamem_heap_at_va(&rt.heap, aligned_off);
	offbuf = dmamem_heap_at_va(&rt.heap, offbuf_off);

	for (size_t c = 0; c < sizeof(cases) / sizeof(*cases); ++c) {
		size_t nbytes = cases[c].npages * PAGESIZE;
		uint64_t off = cases[c].page_off;
		uint8_t *dbuf = offbuf + off;
		int failed = 0;

		if (nbytes % lbasz) {
			xnvme_cli_pinf("FAILED: %zu bytes is not a whole number of %u-byte LBAs",
				       nbytes, lbasz);
			err = -EINVAL;
			goto exit;
		}

		memset(aligned, 0xA5, span);
		memset(offbuf, 0x5A, span);

		if (read_lbas(&rt, &ioq, nsid, lbasz, aligned, nbytes, slba)) {
			xnvme_cli_pinf("[off=%4" PRIu64 " nbytes=%5zu] FAILED: aligned read", off,
				       nbytes);
			failed = 1;
		} else if (read_lbas(&rt, &ioq, nsid, lbasz, dbuf, nbytes, slba)) {
			xnvme_cli_pinf("[off=%4" PRIu64 " nbytes=%5zu] FAILED: offset read", off,
				       nbytes);
			failed = 1;
		} else if (memcmp(aligned, dbuf, nbytes)) {
			xnvme_cli_pinf("[off=%4" PRIu64 " nbytes=%5zu] FAILED: data differs", off,
				       nbytes);
			failed = 1;
		} else {
			for (size_t i = 0; i < span; ++i) {
				if (((i < off) || (i >= off + nbytes)) && (offbuf[i] != 0x5A)) {
					xnvme_cli_pinf("[off=%4" PRIu64
						       " nbytes=%5zu] FAILED: byte %zu written",
						       off, nbytes, i);
					failed = 1;
					break;
				}
			}
		}
		if (!failed) {
			xnvme_cli_pinf("[off=%4" PRIu64 " nbytes=%5zu] ok", off, nbytes);
		}
		nfailed += failed;
	}

	err = nfailed ? -EIO : 0;

exit:
	if (bufs_alive) {
		dmamem_heap_free(&rt.heap, offbuf_off);
		dmamem_heap_free(&rt.heap, aligned_off);
	}
	if (ioq_alive) {
		nvme_controller_delete_io_qpair(&rt.ctrlr, &ioq, &rt.heap, sq_off, cq_off,
						prp_off);
	}
	rt_close(&rt);

	return err;
}

#define UPCIE_NVME_OPTS                                         \
	{                                                       \
		{XNVME_CLI_OPT_POSA_TITLE, XNVME_CLI_SKIP},     \
		{XNVME_CLI_OPT_URI, XNVME_CLI_POSA},            \
		{XNVME_CLI_OPT_NON_POSA_TITLE, XNVME_CLI_SKIP}, \
		{XNVME_CLI_OPT_DEV_NSID, XNVME_CLI_LOPT},       \
	}

static struct xnvme_cli_sub g_subs[] = {
	{
		"rebuild",
		"Rebuild a queue pair from the controller's base and read through it",
		"Rebuild a queue pair from the controller's base and a description of the heap, "
		"over a second mapping of the heap and BAR0, compare its doorbells and addresses "
		"with the original's, and read LBA 0 through it",
		test_rebuild,
		UPCIE_NVME_OPTS,
	},
	{
		"cq-iova",
		"An I/O queue pair whose completion queue is at a caller-supplied address",
		"Create an I/O queue pair with nvme_controller_create_io_qpair_cq_iova() and "
		"check "
		"that completions arrive there and are reaped only once copied into the queue "
		"pair's own completion queue",
		test_cq_iova,
		UPCIE_NVME_OPTS,
	},
	{
		"nqueues",
		"Create I/O queue pairs up to the controller's allocation",
		"Compare the counts in the controller's base with Get Features Number of Queues, "
		"then create I/O queue pairs until the next fails with -ENOMEM",
		test_nqueues,
		UPCIE_NVME_OPTS,
	},
	{
		"read-offset",
		"Read into buffers at sub-page offsets",
		"Read the same LBAs into a page-aligned buffer and into buffers at sub-page "
		"offsets, and compare; the namespace is not written",
		test_read_offset,
		UPCIE_NVME_OPTS,
	},
};

static struct xnvme_cli g_cli = {
	.title = "Test the NVMe driver of the upcie backend on a controller",
	.descr_short = "Test the NVMe driver of the upcie backend on a controller",
	.subs = g_subs,
	.nsubs = sizeof g_subs / sizeof(*g_subs),
};

int
main(int argc, char **argv)
{
	return xnvme_cli_run(&g_cli, argc, argv, XNVME_CLI_INIT_NONE);
}
