// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller: open, close, admin commands and I/O queue pairs
 * ================================================================
 *
 * The struct nvme_controller the driver is built around, on a device opened
 * with upcie_device.h, whatever the backend, with its queues sub-allocated
 * from a caller-provided dmamem_heap. The heap's IOVAs are what the device
 * reaches: an IOAS the device is attached to through a vfio cdev, a type1
 * container through a vfio group, or physical addresses through
 * uio_pci_generic with iommu=pt or iommu=off.
 *
 * nvme_controller_open() runs the CC.EN and CSTS.RDY enable sequence on the
 * mapped BAR0, and nvme_controller_close() the CC.SHN and CSTS.SHST shutdown
 * sequence before it clears CC.EN. The admin queue and the I/O queue pairs
 * are submitted to and reaped with nvme_qpair_enqueue(),
 * nvme_qpair_sqdb_update() and nvme_qpair_reap_cpl(), or, for a command waited for,
 * nvme_qpair_reap_cid().
 *
 * @file nvme_controller.h
 * @version 0.13.0
 */

/**
 * Admin command timeout in milliseconds, the default admin_timeout of the Linux NVMe driver
 */
#define NVME_ADMIN_TIMEOUT_MS 60000

/**
 * Shutdown processing timeout in milliseconds for a controller whose RTD3E is not known, the
 * lower bound SPDK applies to RTD3E
 */
#define NVME_SHUTDOWN_TIMEOUT_MS 10000

/**
 * What a controller is, as another process using it needs to know
 *
 * Values only, no pointers, so it can be handed to another process as it is.
 * A process given it builds a controller of its own around it, with its own
 * BAR0 mapping, heap view and admin-less queues.
 */
struct nvme_controller_base {
	uint64_t cap;              ///< Controller Capabilities, as read at open
	uint32_t cc;               ///< Controller Configuration, as written at enable
	uint32_t timeout_ms;       ///< CSTS.RDY transition timeout in milliseconds, from CAP.TO
	uint32_t admin_timeout_ms; ///< Admin command timeout in milliseconds
	uint16_t nsqa;             ///< I/O Submission Queues allocated, by Number of Queues
	uint16_t ncqa;             ///< I/O Completion Queues allocated, by Number of Queues
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_controller_base) == 24,
		    "nvme_controller_base changed size; another process reads it as it is")

/**
 * An NVMe controller on a device the caller opened
 *
 * The caller opens dev with one of upcie_device_open_uio(),
 * upcie_device_open_vfio_cdev() and upcie_device_open_vfio_type1(), then
 * nvme_controller_open(); after nvme_controller_close() it closes
 * dev with upcie_device_close().
 */
struct nvme_controller {
	struct upcie_device dev;              ///< The PCIe function, opened by the caller
	struct nvme_qpair aq;                 ///< Admin qpair
	uint64_t qids[NVME_QID_BITMAP_WORDS]; ///< Allocation status of IO queues

	size_t aq_sq_offset;  ///< Admin SQ offset in the heap given to open
	size_t aq_cq_offset;  ///< Admin CQ offset in the heap given to open
	size_t aq_prp_offset; ///< Admin PRP scratch offset in the heap given to open
	int aq_alive;         ///< Whether the aq_*_offset hold live allocations

	uint32_t csts; ///< Controller Status Register Value

	/// CSTS.SHST completion timeout in milliseconds; NVME_SHUTDOWN_TIMEOUT_MS from
	/// nvme_controller_reset_via_bar0(), raised by a caller that knows RTD3E
	uint32_t shutdown_timeout_ms;

	struct nvme_controller_base base; ///< What another process using it needs to know

	/// Closed with its device, as the kernel asked the device back; only memory is left
	int removed;
};

/**
 * Zero the controller, but not the device it is on
 */
static inline void
nvme_controller_zero(struct nvme_controller *ctrlr)
{
	struct upcie_device dev = ctrlr->dev;

	memset(ctrlr, 0, sizeof(*ctrlr));
	ctrlr->dev = dev;
}

/**
 * Sends a Delete I/O Completion Queue admin command for `qid`
 *
 * @param ctrlr Pointer to a pre-allocated NVMe controller
 * @param qid The identifier of the completion-queue to delete
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
nvme_controller_delete_io_cq(struct nvme_controller *ctrlr, uint16_t qid)
{
	struct nvme_command cmd    = {0};
	struct nvme_completion cpl = {0};

	cmd.opc   = 0x4; ///< Delete I/O Completion Queue
	cmd.cdw10 = qid;

	return nvme_qpair_submit_sync(&ctrlr->aq, &cmd, ctrlr->base.admin_timeout_ms, &cpl);
}

/**
 * Sends Set Features Number of Queues for the most I/O queues and keeps the counts allocated
 *
 * The first successful Set Features of Number of Queues after a Controller Level Reset allocates
 * the I/O queues, and the allocation holds until the next reset. The controller can allocate
 * fewer queues than requested, and an I/O queue identifier above the count it allocated is
 * invalid. So a controller is sent this after enable, before any I/O queue is created.
 *
 * A controller that fails the Set Features is asked Get Features Number of Queues instead, and
 * the counts kept are the allocation it made without a request.
 *
 * @param ctrlr Pointer to an enabled NVMe controller with no I/O queues
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
nvme_controller_set_nqueues(struct nvme_controller *ctrlr)
{
	struct nvme_command cmd    = {0};
	struct nvme_completion cpl = {0};
	uint32_t nsqa, ncqa;
	int err;

	cmd.opc   = 0x9;        ///< Set Features
	cmd.cdw10 = 0x7;        ///< Number of Queues
	cmd.cdw11 = 0xFFFEFFFE; ///< NCQR and NSQR, 0's based, the largest a request can be

	err = nvme_qpair_submit_sync(&ctrlr->aq, &cmd, ctrlr->base.admin_timeout_ms, &cpl);
	if (err) {
		UPCIE_DEBUG("INFO: Set Features Number of Queues; err(%d) status(0x%x)", err,
			    cpl.status);

		memset(&cmd, 0, sizeof(cmd));
		memset(&cpl, 0, sizeof(cpl));
		cmd.opc   = 0xA; ///< Get Features
		cmd.cdw10 = 0x7; ///< Number of Queues, current value

		err = nvme_qpair_submit_sync(&ctrlr->aq, &cmd, ctrlr->base.admin_timeout_ms, &cpl);
		if (err) {
			UPCIE_DEBUG("FAILED: Get Features Number of Queues; err(%d)", err);
			return err;
		}
	}

	// NSQA and NCQA are 0's based, and 0xFFFF is not a count a controller can allocate
	nsqa             = cpl.cdw0 & 0xFFFF;
	ncqa             = cpl.cdw0 >> 16;
	ctrlr->base.nsqa = (nsqa < 0xFFFE ? nsqa : 0xFFFE) + 1;
	ctrlr->base.ncqa = (ncqa < 0xFFFE ? ncqa : 0xFFFE) + 1;

	return 0;
}

/**
 * Allocates the lowest free I/O queue identifier that the controller allocated a queue pair for
 *
 * @param ctrlr Pointer to an NVMe controller sent nvme_controller_set_nqueues()
 *
 * @return The identifier on success; -ENOMEM when every identifier from 1 to the smaller of
 *         `nsqa` and `ncqa` is allocated.
 */
static inline int
nvme_controller_qid_alloc(struct nvme_controller *ctrlr)
{
	uint32_t nqpairs =
		ctrlr->base.nsqa < ctrlr->base.ncqa ? ctrlr->base.nsqa : ctrlr->base.ncqa;
	int qid;

	qid = nvme_qid_find_free(ctrlr->qids);
	if (qid < 1 || (uint32_t)qid > nqpairs) {
		return -ENOMEM;
	}

	return nvme_qid_alloc(ctrlr->qids, qid) ? -ENOMEM : qid;
}

/**
 * Read CAP, derive the controller's timeouts, disable the controller, wait
 * for CSTS.RDY=0.
 *
 * The caller uses *cap_out when programming CC on enable.
 *
 * @return 0 on success; the error of the wait when CSTS.RDY does not drop;
 * -ENOTSUP when CAP.MPSMIN is above 0, as the queues and the PRPs are laid out
 * in 4 KiB pages and nvme_controller_enable_via_bar0() writes CC.MPS=0. The
 * controller is left disabled.
 */
static inline int
nvme_controller_reset_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0, uint64_t *cap_out)
{
	uint64_t cap = nvme_mmio_cap_read(bar0);
	int err;

	ctrlr->base.cap              = cap;
	ctrlr->base.timeout_ms       = nvme_reg_cap_get_to(cap) * 500;
	ctrlr->base.admin_timeout_ms = NVME_ADMIN_TIMEOUT_MS;
	ctrlr->shutdown_timeout_ms   = NVME_SHUTDOWN_TIMEOUT_MS;

	nvme_mmio_cc_disable(bar0);

	err = nvme_mmio_csts_wait_until_not_ready(bar0, ctrlr->base.timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_not_ready(); err(%d)", err);
		return err;
	}

	// After the wait: a removed controller reads CAP as all ones, the wait reports it
	if (nvme_reg_cap_get_mpsmin(cap)) {
		UPCIE_DEBUG("FAILED: CAP.MPSMIN(%u); smallest page is %u bytes, above 4096",
			    nvme_reg_cap_get_mpsmin(cap), 4096U << nvme_reg_cap_get_mpsmin(cap));
		return -ENOTSUP;
	}

	*cap_out = cap;
	return 0;
}

/**
 * Program CC with the standard defaults and wait for CSTS.RDY=1.
 *
 * The AQA/ASQ/ACQ programming must have already happened (via
 * nvme_mmio_aq_setup) so the controller finds the admin queue on
 * enable.
 */
static inline int
nvme_controller_enable_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0, uint64_t cap)
{
	uint32_t css = (nvme_reg_cap_get_css(cap) & (1 << 6)) ? 0x6 : 0x0;
	uint32_t cc  = 0;
	int err;

	cc = nvme_reg_cc_set_css(cc, css);
	cc = nvme_reg_cc_set_shn(cc, 0x0);
	cc = nvme_reg_cc_set_mps(cc, 0x0);
	cc = nvme_reg_cc_set_ams(cc, 0x0);
	cc = nvme_reg_cc_set_iosqes(cc, 6);
	cc = nvme_reg_cc_set_iocqes(cc, 4);
	cc = nvme_reg_cc_set_en(cc, 0x1);

	nvme_mmio_cc_write(bar0, cc);
	ctrlr->base.cc = cc;

	err = nvme_mmio_csts_wait_until_ready(bar0, ctrlr->base.timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_ready(); err(%d)", err);
		return err;
	}

	return 0;
}

/**
 * Notify an enabled controller of a normal shutdown and wait for CSTS.SHST to
 * report completion.
 *
 * CC.EN stays set; the caller disables the controller afterwards with the
 * CC.EN=0 sequence. A controller with CC.EN=0, CSTS.CFS=1 or CSTS.RDY=0, or
 * one whose shutdown already completed, is left as it is. A removed controller
 * reads all ones and takes the CSTS.CFS path.
 *
 * @return 0 on success, and on a controller left as it is: CC.EN=0, CSTS.CFS=1,
 * CSTS.RDY=0 or CSTS.SHST=complete; -EINVAL when ctrlr->shutdown_timeout_ms is
 * 0, as on a controller that did not come through
 * nvme_controller_reset_via_bar0(); the error of the wait otherwise: -ETIMEDOUT
 * when CSTS.SHST does not report completion in time, -EIO when CSTS.CFS comes
 * up during it, -ENODEV when CSTS turns to all ones.
 */
static inline int
nvme_controller_shutdown_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0)
{
	uint32_t cc, csts;
	int err;

	if (!ctrlr->shutdown_timeout_ms) {
		return -EINVAL;
	}

	cc = nvme_mmio_cc_read(bar0);
	if (!nvme_reg_cc_get_en(cc)) {
		return 0;
	}

	csts = nvme_mmio_csts_read(bar0);
	if (nvme_reg_csts_get_cfs(csts) || !nvme_reg_csts_get_rdy(csts)) {
		return 0;
	}

	if (nvme_reg_csts_get_shst(csts) == NVME_CSTS_SHST_COMPLETE) {
		return 0;
	}

	nvme_mmio_cc_shutdown(bar0, NVME_CC_SHN_NORMAL);

	err = nvme_mmio_csts_wait_until_shutdown_complete(bar0, ctrlr->shutdown_timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_shutdown_complete(); err(%d) "
			    "csts(0x%" PRIx32 ")",
			    err, nvme_mmio_csts_read(bar0));
		return err;
	}

	return 0;
}

/**
 * Allocate SQ, CQ, and a request pool with per-request PRP-list scratch
 * for a queue pair from a dmamem_heap, and populate the nvme_qpair
 * fields the submit/reap primitives read.
 *
 * The heap stays with the caller. Use nvme_qpair_term to free,
 * passing back the same offsets returned here.
 *
 * A queue holds depth - 1 commands, each needing a request-pool identifier,
 * and an I/O queue holds at most CAP.MQES + 1 entries (the admin queue is
 * bounded by AQA). A depth past either is refused here, not at first use.
 *
 * @param qp             Queue pair to populate; fully memset before use.
 * @param qid            NVMe queue identifier (0 for the admin queue).
 * @param depth          Queue depth in entries.
 * @param bar0           mmap'd BAR0 base; used to derive SQ/CQ doorbell
 *                       addresses via CAP.DSTRD.
 * @param heap           dmamem_heap the SQ, CQ, and PRP scratch are
 *                       carved from.
 * @param sq_offset_out  On success, heap offset of the SQ allocation.
 * @param cq_offset_out  On success, heap offset of the CQ allocation.
 * @param prp_offset_out On success, heap offset of the per-request PRP
 *                       scratch region (needed by nvme_qpair_term).
 * @param sq_iova_out    On success, IOVA of the SQ (for AQA/ASQ or
 *                       CREATE_IO_SQ).
 * @param cq_iova_out    On success, IOVA of the CQ (for AQA/ACQ or
 *                       CREATE_IO_CQ).
 *
 * @return 0 on success; -ERANGE for a depth the request pool or the controller
 *         cannot hold; another negative errno on allocation failure.
 */
static inline int
nvme_qpair_init(struct nvme_qpair *qp, uint32_t qid, uint16_t depth, uint8_t *bar0,
		struct dmamem_heap *heap, size_t *sq_offset_out, size_t *cq_offset_out,
		size_t *prp_offset_out, uint64_t *sq_iova_out, uint64_t *cq_iova_out)
{
	uint64_t cap     = nvme_mmio_cap_read(bar0);
	size_t sq_bytes  = (size_t)depth * sizeof(struct nvme_command);
	size_t cq_bytes  = (size_t)depth * sizeof(struct nvme_completion);
	size_t sq_offset = 0, cq_offset = 0, prp_offset = 0;
	int err;

	if (depth < 2 || depth - 1 > NVME_REQUEST_POOL_LEN ||
	    (qid && depth - 1 > nvme_reg_cap_get_mqes(cap))) {
		UPCIE_DEBUG("FAILED: depth(%u) > pool(%u) + 1 or > MQES(%u) + 1", depth,
			    NVME_REQUEST_POOL_LEN, nvme_reg_cap_get_mqes(cap));
		return -ERANGE;
	}

	memset(qp, 0, sizeof(*qp));
	qp->qid               = qid;
	qp->depth             = depth;
	qp->phase             = 1;
	qp->tail_last_written = UINT16_MAX;
	qp->sqdb              = bar0 + nvme_reg_sqtdbl(cap, qid);
	qp->cqdb              = bar0 + nvme_reg_cqhdbl(cap, qid);

	/* One element: the controller walks the queue from a single base. */
	err = dmamem_heap_alloc_array_aligned(heap, 1, sq_bytes, 4096, &sq_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_heap_alloc_array_aligned(sq); err(%d)", err);
		return err;
	}

	err = dmamem_heap_alloc_array_aligned(heap, 1, cq_bytes, 4096, &cq_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_heap_alloc_array_aligned(cq); err(%d)", err);
		dmamem_heap_free(heap, sq_offset);
		return err;
	}

	qp->rpool = nvme_request_pool_alloc();
	if (!qp->rpool) {
		UPCIE_DEBUG("FAILED: nvme_request_pool_alloc(); errno(%d)", errno);
		dmamem_heap_free(heap, cq_offset);
		dmamem_heap_free(heap, sq_offset);
		return -errno;
	}
	nvme_request_pool_init(qp->rpool);

	err = nvme_request_pool_init_prps(qp->rpool, heap, &prp_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_request_pool_init_prps(); err(%d)", err);
		free(qp->rpool);
		qp->rpool = NULL;
		dmamem_heap_free(heap, cq_offset);
		dmamem_heap_free(heap, sq_offset);
		return err;
	}

	qp->sq = dmamem_heap_at_va(heap, sq_offset);
	qp->cq = dmamem_heap_at_va(heap, cq_offset);
	memset(qp->sq, 0, sq_bytes);
	memset(qp->cq, 0, cq_bytes);

	*sq_offset_out  = sq_offset;
	*cq_offset_out  = cq_offset;
	*prp_offset_out = prp_offset;
	*sq_iova_out    = dmamem_heap_at_iova(heap, sq_offset);
	*cq_iova_out    = dmamem_heap_at_iova(heap, cq_offset);

	return 0;
}

/**
 * Release the SQ, CQ, and request pool of a qp initialised by
 * nvme_qpair_init.
 *
 * @param qp          Queue pair to release; memset to zero on return.
 * @param heap        The heap the SQ, CQ, and PRP scratch were carved from.
 * @param sq_offset   SQ offset returned by nvme_qpair_init.
 * @param cq_offset   CQ offset returned by nvme_qpair_init.
 * @param prp_offset  PRP scratch offset returned by nvme_qpair_init.
 */
static inline void
nvme_qpair_term(struct nvme_qpair *qp, struct dmamem_heap *heap, size_t sq_offset,
		size_t cq_offset, size_t prp_offset)
{
	if (qp->rpool) {
		nvme_request_pool_term_prps(qp->rpool, heap, prp_offset);
		free(qp->rpool);
		qp->rpool = NULL;
	}
	if (qp->sq) {
		dmamem_heap_free(heap, sq_offset);
	}
	if (qp->cq) {
		dmamem_heap_free(heap, cq_offset);
	}
	memset(qp, 0, sizeof(*qp));
}

/**
 * Set a queue pair up empty again in the memory it has, as nvme_qpair_init() leaves it, for a
 * controller that was reset and holds the queue no longer; its requests in flight are lost
 */
static inline void
nvme_qpair_rewind(struct nvme_qpair *qp)
{
	memset(qp->sq, 0, (size_t)qp->depth * sizeof(struct nvme_command));
	memset(qp->cq, 0, (size_t)qp->depth * sizeof(struct nvme_completion));
	qp->tail              = 0;
	qp->tail_last_written = UINT16_MAX;
	qp->head              = 0;
	qp->phase             = 1;
	nvme_request_pool_init(qp->rpool);
}

/**
 * Open the NVMe controller on ctrlr->dev, a device the caller opened
 *
 * Maps BAR0, disables the controller, and only then sets Bus Master: a
 * controller found enabled still has ASQ and ACQ from whoever used it last,
 * and must not DMA before CSTS.RDY=0 was seen. Then the admin queue is taken
 * from heap, the controller is enabled and sent Set Features Number of Queues.
 * When a step after the reset fails, Bus Master is cleared again before the
 * admin queue goes back to heap, also if it was set before the open, since the
 * controller may be left enabled.
 *
 * @param ctrlr The controller; everything but dev is zeroed
 * @param heap  dmamem_heap the admin queue is taken from; it must outlive the
 *              controller, and is given again to nvme_controller_close()
 *
 * @return 0 on success, negative errno on error, with the controller zeroed
 *         and dev still open. -EBUSY when a step after the reset failed and Bus
 *         Master could not be cleared: the admin queue's SQ, CQ and PRP scratch
 *         stay allocated in heap, and the controller may still DMA into them,
 *         so the memory under heap must not be released before the process
 *         ends.
 */
static inline int
nvme_controller_open(struct nvme_controller *ctrlr, struct dmamem_heap *heap)
{
	uint64_t sq_iova = 0, cq_iova = 0;
	uint64_t cap;
	uint8_t *bar0;
	int err;

	if (!ctrlr || !heap || !ctrlr->dev.backend) {
		return -EINVAL;
	}

	nvme_controller_zero(ctrlr);
	nvme_qid_bitmap_init(ctrlr->qids);

	err = upcie_device_bar_map(&ctrlr->dev, 0);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_device_bar_map(BAR0); err(%d)", err);
		goto out;
	}
	bar0 = ctrlr->dev.func.bars[0].region;

	err = nvme_controller_reset_via_bar0(ctrlr, bar0, &cap);
	if (err) {
		goto out;
	}

	err = upcie_device_bus_master_set(&ctrlr->dev, 1);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(on); err(%d)", err);
		goto out;
	}

	err = nvme_qpair_init(&ctrlr->aq, 0, 256, bar0, heap, &ctrlr->aq_sq_offset,
			      &ctrlr->aq_cq_offset, &ctrlr->aq_prp_offset, &sq_iova, &cq_iova);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_qpair_init(aq); err(%d)", err);
		goto fail;
	}
	ctrlr->aq_alive = 1;

	nvme_mmio_aq_setup(bar0, sq_iova, cq_iova, ctrlr->aq.depth);

	err = nvme_controller_enable_via_bar0(ctrlr, bar0, cap);
	if (err) {
		goto fail;
	}

	err = nvme_controller_set_nqueues(ctrlr);
	if (err) {
		goto fail;
	}

	return 0;

fail:
	// The controller may be left with CC.EN=1 and the admin queue's addresses; without Bus
	// Master it cannot reach them. If that cannot be taken away the queue's memory is kept
	if (upcie_device_bus_master_set(&ctrlr->dev, 0) && ctrlr->aq_alive) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(off) after err(%d); keeping the "
			    "admin queue",
			    err);
		free(ctrlr->aq.rpool);
		err = -EBUSY;
	} else if (ctrlr->aq_alive) {
		nvme_qpair_term(&ctrlr->aq, heap, ctrlr->aq_sq_offset, ctrlr->aq_cq_offset,
				ctrlr->aq_prp_offset);
	}
out:
	nvme_controller_zero(ctrlr);
	return err;
}

/**
 * Reset an open controller and set it up again, with the admin queue in the memory it has
 *
 * Notifies the controller of shutdown, disables it, sets the admin queue up empty, enables the
 * controller and sets the number of queues, as nvme_controller_open() does. The I/O queue pairs
 * are gone with the reset, while their qids stay taken and their memory allocated: the caller
 * creates each again with nvme_controller_io_qpair_create_cmds() or gives it back with
 * nvme_controller_io_qpair_free(). Uses no heap memory, only the addresses of the admin queue.
 *
 * @return 0 on success; -EINVAL for a controller without BAR0 or admin queue; otherwise the
 *         error of nvme_controller_reset_via_bar0(), which leaves the controller as it was, or
 *         of nvme_controller_enable_via_bar0() or nvme_controller_set_nqueues(), after which the
 *         controller holds no I/O queue
 */
static inline int
nvme_controller_reset(struct nvme_controller *ctrlr, struct dmamem_heap *heap)
{
	uint8_t *bar0 = ctrlr->dev.func.bars[0].region;
	uint64_t cap;
	int err;

	if (!bar0 || !ctrlr->aq_alive) {
		return -EINVAL;
	}

	err = nvme_controller_shutdown_via_bar0(ctrlr, bar0);
	if (err) {
		UPCIE_DEBUG("INFO: nvme_controller_shutdown_via_bar0(); err(%d)", err);
	}
	err = nvme_controller_reset_via_bar0(ctrlr, bar0, &cap);
	if (err) {
		return err;
	}

	nvme_qpair_rewind(&ctrlr->aq);
	nvme_mmio_aq_setup(bar0, dmamem_heap_at_iova(heap, ctrlr->aq_sq_offset),
			   dmamem_heap_at_iova(heap, ctrlr->aq_cq_offset), ctrlr->aq.depth);

	err = nvme_controller_enable_via_bar0(ctrlr, bar0, cap);
	if (err) {
		return err;
	}

	return nvme_controller_set_nqueues(ctrlr);
}

/**
 * Close a controller opened with nvme_controller_open()
 *
 * Notifies the controller of shutdown and disables it. A controller whose
 * CSTS.RDY does not drop may still DMA into the admin queue, so Bus Master is
 * cleared before the queue goes back to heap. A removed controller, reading
 * all ones, is released without that. With BAR0 not mapped only the queue is
 * released. dev stays open, with BAR0 mapped; upcie_device_close() closes it.
 *
 * @param ctrlr The controller; everything but dev is zeroed on return
 * @param heap  The heap given to nvme_controller_open()
 *
 * @return 0 on success; the first negative errno of the teardown otherwise.
 *         -EBUSY when CSTS.RDY did not drop and Bus Master could not be
 *         cleared: the admin queue stays allocated in heap, as described for
 *         nvme_controller_open().
 */
static inline int
nvme_controller_close(struct nvme_controller *ctrlr, struct dmamem_heap *heap)
{
	uint8_t *bar0 = ctrlr->dev.func.bars[0].region;
	int first_err = 0;
	int shn_err   = 0;
	int bm_err    = 0;
	int err;

	if (bar0) {
		shn_err = nvme_controller_shutdown_via_bar0(ctrlr, bar0);
		nvme_mmio_cc_disable(bar0);
		if (ctrlr->base.timeout_ms) {
			err = nvme_mmio_csts_wait_until_not_ready(bar0, ctrlr->base.timeout_ms);
			if (err) {
				first_err = err;
			}
		}
		// Still enabled, it may DMA; -ENODEV is a removed controller, which cannot
		if (first_err && first_err != -ENODEV) {
			bm_err = upcie_device_bus_master_set(&ctrlr->dev, 0);
		}
	}

	if (ctrlr->aq_alive && bm_err) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(off) after err(%d); err(%d), "
			    "keeping the admin queue",
			    first_err, bm_err);
		free(ctrlr->aq.rpool);
		first_err = -EBUSY;
	} else if (ctrlr->aq_alive) {
		nvme_qpair_term(&ctrlr->aq, heap, ctrlr->aq_sq_offset, ctrlr->aq_cq_offset,
				ctrlr->aq_prp_offset);
	}

	// A shutdown timeout is reported only when the CC.EN=0 sequence and the release that
	// follow it succeed, so a caller acting on a CSTS.RDY timeout is not shown this instead
	if (shn_err && !first_err) {
		first_err = shn_err;
	}

	nvme_controller_zero(ctrlr);
	return first_err;
}

/**
 * Submit an admin command and wait for its completion
 *
 * This helper does a manual enqueue + doorbell + reap with a
 * caller-supplied CID. The CID must not be one that the admin queue's
 * request pool holds for a command in flight. The completion is taken by
 * that CID with nvme_qpair_reap_cid(), so the rules of that function
 * apply: no other command may be in flight, except those that timed out
 * and those whose completion ctrlr->aq.cpl_other takes.
 */
static inline int
nvme_admin_sync(struct nvme_controller *ctrlr, struct nvme_command *cmd, uint16_t cid,
		struct nvme_completion *cpl)
{
	int err;

	cmd->cid = cid;

	err = nvme_qpair_enqueue(&ctrlr->aq, cmd);
	if (err) {
		return err;
	}
	nvme_qpair_sqdb_update(&ctrlr->aq);

	err = nvme_qpair_reap_cid(&ctrlr->aq, cid, ctrlr->base.admin_timeout_ms, cpl);
	if (err) {
		return err;
	}
	if ((cpl->status >> 1) & 0x7FF) {
		UPCIE_DEBUG("FAILED: admin CQE status=0x%x", cpl->status);
		return -EIO;
	}
	return 0;
}

/**
 * Take a qid and the heap memory of an I/O queue pair, without telling the
 * controller
 *
 * The first of the four phases that nvme_controller_create_io_qpair_at()
 * and nvme_controller_delete_io_qpair() run in order. The two phases
 * that use the heap, this one and nvme_controller_io_qpair_free(),
 * submit no admin command, and the two that submit admin commands,
 * nvme_controller_io_qpair_create_cmds() and
 * nvme_controller_io_qpair_delete_cmds(), use no heap. A caller that runs admin
 * commands on a thread of its own thereby guards the heap with a lock that no
 * admin command holds.
 *
 * @param ctrlr An opened controller; its qid comes from ctrlr->qids
 * @param qp Queue pair to populate; fully memset before use
 * @param sq_iova_out On success, the IOVA of the SQ in the heap
 * @param cq_iova_out On success, the IOVA of the CQ in the heap
 *
 * @return 0 on success; -ENOMEM when no queue identifier is free; as
 *         nvme_qpair_init() otherwise, with nothing taken
 */
static inline int
nvme_controller_io_qpair_alloc(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
			       uint16_t depth, struct dmamem_heap *heap, size_t *sq_offset_out,
			       size_t *cq_offset_out, size_t *prp_offset_out,
			       uint64_t *sq_iova_out, uint64_t *cq_iova_out)
{
	uint16_t qid;
	int err;

	err = nvme_controller_qid_alloc(ctrlr);
	if (err < 0) {
		return err;
	}
	qid = err;

	err = nvme_qpair_init(qp, qid, depth, ctrlr->dev.func.bars[0].region, heap, sq_offset_out,
			      cq_offset_out, prp_offset_out, sq_iova_out, cq_iova_out);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_qpair_init(io); err(%d)", err);
		nvme_qid_free(ctrlr->qids, qid);
		return err;
	}

	return 0;
}

/**
 * Give back the qid and the heap memory of nvme_controller_io_qpair_alloc()
 *
 * Only once the controller no longer reaches the queues: before
 * nvme_controller_io_qpair_create_cmds(), after it returned -EIO, or after
 * nvme_controller_io_qpair_delete_cmds() succeeded.
 */
static inline void
nvme_controller_io_qpair_free(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
			      struct dmamem_heap *heap, size_t sq_offset, size_t cq_offset,
			      size_t prp_offset)
{
	uint16_t qid = qp->qid;

	nvme_qpair_term(qp, heap, sq_offset, cq_offset, prp_offset);
	nvme_qid_free(ctrlr->qids, qid);
}

/**
 * Submit Create I/O Completion Queue and Create I/O Submission Queue for qp
 *
 * The controller reads submissions from sq_iova and completes into cq_iova.
 * When the SQ's create fails, the CQ is deleted again. Uses no heap.
 *
 * @return 0 on success; -EIO when the controller refused a create and holds
 *         neither queue; otherwise, as nvme_admin_sync() or -EBUSY for a CQ
 *         whose delete the controller refused, the controller may still reach
 *         the queues, so their memory and qid are not to be given back
 */
static inline int
nvme_controller_io_qpair_create_cmds(struct nvme_controller *ctrlr, const struct nvme_qpair *qp,
				     uint64_t sq_iova, uint64_t cq_iova)
{
	struct nvme_command cmd    = {0};
	struct nvme_completion cpl = {0};
	int err;

	cmd.opc   = 0x5; /* Create I/O Completion Queue */
	cmd.prp1  = cq_iova;
	cmd.cdw10 = ((uint32_t)(qp->depth - 1) << 16) | qp->qid;
	cmd.cdw11 = 0x1; /* Physically contiguous, no interrupts */
	err       = nvme_admin_sync(ctrlr, &cmd, 2, &cpl);
	if (err) {
		UPCIE_DEBUG("FAILED: CREATE_IO_CQ(qid=%u); err(%d)", qp->qid, err);
		return err;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&cpl, 0, sizeof(cpl));
	cmd.opc   = 0x1; /* Create I/O Submission Queue */
	cmd.prp1  = sq_iova;
	cmd.cdw10 = ((uint32_t)(qp->depth - 1) << 16) | qp->qid;
	cmd.cdw11 = ((uint32_t)qp->qid << 16) | 0x1; /* CQID | physically contiguous */
	err       = nvme_admin_sync(ctrlr, &cmd, 3, &cpl);
	if (err) {
		struct nvme_command drop        = {0};
		struct nvme_completion drop_cpl = {0};

		int drop_err;

		UPCIE_DEBUG("FAILED: CREATE_IO_SQ(qid=%u); err(%d)", qp->qid, err);
		drop.opc   = 0x4; /* Delete I/O Completion Queue */
		drop.cdw10 = qp->qid;
		drop_err   = nvme_admin_sync(ctrlr, &drop, 4, &drop_cpl);
		if (drop_err && (err == -EIO)) {
			UPCIE_DEBUG("FAILED: DELETE_IO_CQ(qid=%u); err(%d)", qp->qid, drop_err);
			return (drop_err == -EIO) ? -EBUSY : drop_err;
		}
		return err;
	}

	return 0;
}

/**
 * Submit Delete I/O Submission Queue and Delete I/O Completion Queue for qp
 *
 * Both are submitted, also when the first fails. Uses no heap. After an error
 * the controller may still reach the queues, so their memory and qid are kept
 * for the life of the runtime rather than given back.
 *
 * @return 0 when the controller let go, the first delete's error otherwise
 */
static inline int
nvme_controller_io_qpair_delete_cmds(struct nvme_controller *ctrlr, const struct nvme_qpair *qp)
{
	struct nvme_command cmd    = {0};
	struct nvme_completion cpl = {0};
	int first_err              = 0;
	int err;

	cmd.opc   = 0x0; /* Delete I/O Submission Queue */
	cmd.cdw10 = qp->qid;
	err       = nvme_admin_sync(ctrlr, &cmd, 5, &cpl);
	if (err) {
		first_err = err;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&cpl, 0, sizeof(cpl));
	cmd.opc   = 0x4; /* Delete I/O Completion Queue */
	cmd.cdw10 = qp->qid;
	err       = nvme_admin_sync(ctrlr, &cmd, 6, &cpl);
	if (err && !first_err) {
		first_err = err;
	}
	if (first_err) {
		UPCIE_DEBUG("FAILED: delete(qid=%u); err(%d)", qp->qid, first_err);
	}

	return first_err;
}

/**
 * Create an I/O queue pair, with the SQ and CQ where the caller says
 *
 * As nvme_controller_create_io_qpair(), but the controller reads
 * submissions from sq_iova and completes into cq_iova. The SQ and CQ in the
 * heap are still allocated and qp->sq and qp->cq point at them; a caller that
 * places the CQ elsewhere keeps the one in the heap a copy of it so the reap
 * primitives work unchanged. A CQ beside the data in a peer's memory is not
 * held behind the data it announces, and a device submitting I/O itself needs
 * its SQ where it can write the entries. An address of 0 means the queue
 * in the heap.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 * @param sq_iova Where the controller reads submissions; 0 for the SQ in the heap
 * @param cq_iova Where the controller writes completions; 0 for the CQ in the heap
 *
 * @return 0 on success, negative errno on error; -ENOMEM when no queue
 *         identifier is free, -ERANGE for a depth the request pool or the
 *         controller cannot hold, -EIO when the controller refused a create;
 *         after another error of nvme_controller_io_qpair_create_cmds(), the
 *         queue pair keeps its memory and qid
 */
static inline int
nvme_controller_create_io_qpair_at(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				   uint16_t depth, struct dmamem_heap *heap, size_t *sq_offset_out,
				   size_t *cq_offset_out, size_t *prp_offset_out, uint64_t sq_iova,
				   uint64_t cq_iova)
{
	uint64_t sq_heap_iova = 0, cq_heap_iova = 0;
	int err;

	err = nvme_controller_io_qpair_alloc(ctrlr, qp, depth, heap, sq_offset_out, cq_offset_out,
					     prp_offset_out, &sq_heap_iova, &cq_heap_iova);
	if (err) {
		return err;
	}
	err = nvme_controller_io_qpair_create_cmds(ctrlr, qp, sq_iova ? sq_iova : sq_heap_iova,
						   cq_iova ? cq_iova : cq_heap_iova);
	if (err == -EIO) {
		nvme_controller_io_qpair_free(ctrlr, qp, heap, *sq_offset_out, *cq_offset_out,
					      *prp_offset_out);
	}
	if (err) {
		return err;
	}

	return 0;
}

/**
 * Create an I/O queue pair, with the CQ where the caller says
 *
 * nvme_controller_create_io_qpair_at() with the SQ in the heap.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 * @param cq_iova Where the controller writes completions; 0 for the CQ in the heap
 *
 * @return As nvme_controller_create_io_qpair_at()
 */
static inline int
nvme_controller_create_io_qpair_cq_iova(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
					uint16_t depth, struct dmamem_heap *heap,
					size_t *sq_offset_out, size_t *cq_offset_out,
					size_t *prp_offset_out, uint64_t cq_iova)
{
	return nvme_controller_create_io_qpair_at(ctrlr, qp, depth, heap, sq_offset_out,
						  cq_offset_out, prp_offset_out, 0, cq_iova);
}

/**
 * Create an I/O queue pair.
 *
 * Allocates SQ/CQ from the caller's dmamem_heap, then programs the
 * controller via admin CREATE_IO_CQ + CREATE_IO_SQ so the controller
 * knows about the new qpair. The resulting nvme_qpair is compatible
 * with the heap-agnostic submit/reap primitives (nvme_qpair_enqueue,
 * nvme_qpair_sqdb_update, nvme_qpair_reap_cpl).
 *
 * The qid is allocated from the controller's bitmap; the caller must
 * hold on to the returned sq_offset/cq_offset until
 * nvme_controller_delete_io_qpair is called.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 *
 * @return As nvme_controller_create_io_qpair_at()
 */
static inline int
nvme_controller_create_io_qpair(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				uint16_t depth, struct dmamem_heap *heap, size_t *sq_offset_out,
				size_t *cq_offset_out, size_t *prp_offset_out)
{
	return nvme_controller_create_io_qpair_at(ctrlr, qp, depth, heap, sq_offset_out,
						  cq_offset_out, prp_offset_out, 0, 0);
}

/**
 * Delete an I/O queue pair of nvme_controller_create_io_qpair_at().
 *
 * After a failed delete the controller may still DMA into the queue and hold
 * its identifier, so both memory and identifier are kept for the life of the
 * runtime rather than reused.
 *
 * @param ctrlr The controller the queue pair was created on
 * @param qp The queue pair to delete
 * @param heap The dmamem_heap its memory was carved from
 * @param sq_offset Heap offset of the SQ, as returned at creation
 * @param cq_offset Heap offset of the CQ, as returned at creation
 * @param prp_offset Heap offset of the PRP scratch, as returned at creation
 *
 * @return 0 when the controller let go, the first delete's error otherwise
 */
static inline int
nvme_controller_delete_io_qpair(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				struct dmamem_heap *heap, size_t sq_offset, size_t cq_offset,
				size_t prp_offset)
{
	int err;

	err = nvme_controller_io_qpair_delete_cmds(ctrlr, qp);
	if (err) {
		UPCIE_DEBUG("FAILED: delete(qid=%u); err(%d), keeping its memory and its id",
			    qp->qid, err);
		return err;
	}
	nvme_controller_io_qpair_free(ctrlr, qp, heap, sq_offset, cq_offset, prp_offset);

	return 0;
}
