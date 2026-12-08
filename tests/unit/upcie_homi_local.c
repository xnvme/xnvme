// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * HOMI's requests of the NVMe domain, served in-process over host memory
 * ======================================================================
 *
 * The server of xnvme_be_upcie_ipc_serve_local_start() serves one controller that a thread plays:
 * its BAR0 and its admin queue are host memory, its heap a memfd, and the thread completes each
 * admin command it finds behind the tail doorbell, successfully, unless the case mutes it. A
 * client connects with xnvme_be_upcie_ipc_serve_connect_local(), so each request runs HOMI's
 * handlers on the caller's thread, and sends the requests of the NVMe domain:
 *
 * - CTRLR gives the controller's base as opened;
 * - ADMIN_CMD submits Get Features and returns its completion, and returns -EPERM for the commands
 *   that create or delete I/O queues, Doorbell Buffer Config and Asynchronous Event Request;
 * - QPAIR_ALLOC creates a queue pair with a Create I/O CQ and a Create I/O SQ, QPAIR_FREE deletes
 * it with a Delete I/O SQ and a Delete I/O CQ, and a second QPAIR_FREE of it returns -ENOENT;
 * - a queue pair the client still holds when it disconnects is deleted on the client's behalf;
 * - an admin command the controller does not complete within the admin timeout returns -ETIMEDOUT.
 *
 * No device is needed.
 */
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <pthread.h>

#define HEAP_NBYTES (8UL << 20)
#define BAR0_NBYTES 0x2000
#define AQ_DEPTH 32
#define MQES 63
#define ADMIN_TIMEOUT_MS 200
#define URI "0000:00:00.0"

/** The controller the thread plays */
static struct fake {
	struct nvme_controller ctrl;
	uint8_t *bar0;
	pthread_t thread;
	volatile int stop;
	volatile int mute;       ///< Leave the commands without a completion
	uint8_t opcs[64];        ///< The opcodes completed, in order
	volatile uint32_t nopcs; ///< How many of 'opcs' are set
	uint16_t head;           ///< The next submission queue entry to take
	uint16_t cq_tail;
	uint8_t phase;
} g_fake;

static void *
fake_main(void *arg)
{
	struct fake *f = arg;
	struct nvme_command *sq = f->ctrl.aq.sq;
	struct nvme_completion *cq = f->ctrl.aq.cq;

	while (!f->stop) {
		uint32_t tail = __atomic_load_n((uint32_t *)(f->bar0 + NVME_REG_SQ0TDBL),
						__ATOMIC_ACQUIRE);

		if ((tail == f->head) || f->mute) {
			usleep(100);
			continue;
		}
		while (f->head != tail) {
			struct nvme_command *cmd = &sq[f->head];
			volatile struct nvme_completion *cpl = &cq[f->cq_tail];

			f->head = (f->head + 1) % AQ_DEPTH;
			if (f->nopcs < sizeof(f->opcs)) {
				f->opcs[f->nopcs] = cmd->opc;
				__atomic_store_n(&f->nopcs, f->nopcs + 1, __ATOMIC_RELEASE);
			}
			cpl->cdw0 = 0;
			cpl->sqhd = f->head;
			cpl->sqid = 0;
			cpl->cid = cmd->cid;
			__atomic_store_n(&cpl->status, f->phase, __ATOMIC_RELEASE);
			f->cq_tail = (f->cq_tail + 1) % AQ_DEPTH;
			if (!f->cq_tail) {
				f->phase ^= 1;
			}
		}
	}

	return NULL;
}

/** The heap of a memfd, without an IOMMU, as the runtime of a serving process would have it */
static void
rte_up(void)
{
	assert(!dmamem_from_memfd(&g_upcie_rte.aspace.mem.dmem, NULL, HEAP_NBYTES, 4096));
	assert(!dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.aspace.mem.dmem, 4096));
	g_upcie_rte.mode = XNVME_BE_UPCIE_MODE_VFIO_CDEV;
	g_upcie_rte.aspace.kind = UPCIE_IPC_ASPACE_KIND_NONE;
	g_upcie_rte.aspace_alive = 1;
	g_upcie_rte.mem.dmem = &g_upcie_rte.aspace.mem.dmem;
	g_upcie_rte.mem.dmem_alive = 1;
	g_upcie_rte.mem.heap_alive = 1;
}

static void
fake_up(void)
{
	struct nvme_controller *ctrl = &g_fake.ctrl;

	g_fake.bar0 = calloc(1, BAR0_NBYTES);
	assert(g_fake.bar0);
	ctrl->base.cap = (uint64_t)MQES | (1ULL << 24); // CAP.TO of 500 ms, CAP.DSTRD 0
	ctrl->base.cc = (6U << 16) | (4U << 20);        // CC.IOSQES 64 bytes, CC.IOCQES 16
	ctrl->base.admin_timeout_ms = ADMIN_TIMEOUT_MS;
	ctrl->base.nsqa = 4;
	ctrl->base.ncqa = 4;
	nvme_qid_bitmap_init(ctrl->qids);
	*(volatile uint64_t *)g_fake.bar0 = ctrl->base.cap;

	ctrl->dev.backend = UPCIE_IPC_BACKEND_UIO;
	ctrl->dev.device_fd = -1;
	snprintf(ctrl->dev.func.bdf, sizeof(ctrl->dev.func.bdf), "%s", URI);
	ctrl->dev.func.bars[0].region = g_fake.bar0;
	ctrl->dev.func.bars[0].size = BAR0_NBYTES;
	ctrl->dev.func.bars[0].fd = -1;

	ctrl->aq.sq = calloc(AQ_DEPTH, sizeof(struct nvme_command));
	ctrl->aq.cq = calloc(AQ_DEPTH, sizeof(struct nvme_completion));
	ctrl->aq.rpool = nvme_request_pool_alloc();
	assert(ctrl->aq.sq && ctrl->aq.cq && ctrl->aq.rpool);
	nvme_request_pool_init(ctrl->aq.rpool);
	ctrl->aq.sqdb = g_fake.bar0 + NVME_REG_SQ0TDBL;
	ctrl->aq.cqdb = g_fake.bar0 + NVME_REG_SQ0TDBL + 4;
	ctrl->aq.depth = AQ_DEPTH;
	ctrl->aq.tail_last_written = UINT16_MAX;
	ctrl->aq.phase = 1;
	g_fake.phase = 1;

	assert(!pthread_create(&g_fake.thread, NULL, fake_main, &g_fake));
}

/** Send `op` of the NVMe domain in `h`, of `nbytes`, about device 0, and take the reply in it */
static int
request(struct upcie_ipc_conn *conn, struct nvme_ipc_hdr *h, uint32_t op, uint32_t nbytes)
{
	h->hdr.op = UPCIE_IPC_OP_DOMAIN;
	h->hdr.nbytes = nbytes;
	h->hdr.dev_index = 0;
	h->op = op;

	return upcie_ipc_conn_request(conn, &h->hdr, nbytes, NULL, 0, NULL, NULL);
}

static int
admin(struct upcie_ipc_conn *conn, uint8_t opc, struct nvme_completion *cpl)
{
	struct nvme_ipc_admin_cmd a = {0};
	int err;

	a.cmd.opc = opc;
	a.cmd.cdw10 = 0x7; // Number of Queues, for Get Features
	err = request(conn, &a.hdr, NVME_IPC_OP_ADMIN_CMD, sizeof(a));
	if (cpl) {
		*cpl = a.cpl;
	}

	return err;
}

static int
qpair_alloc(struct upcie_ipc_conn *conn, uint32_t *qid)
{
	struct nvme_ipc_qpair_alloc q = {0};
	int err;

	q.depth = 8;
	err = request(conn, &q.hdr, NVME_IPC_OP_QPAIR_ALLOC, sizeof(q));
	*qid = q.qpair.qid;

	return err;
}

static int
qpair_free(struct upcie_ipc_conn *conn, uint32_t qid)
{
	struct nvme_ipc_qpair_free q = {.qid = qid};

	return request(conn, &q.hdr, NVME_IPC_OP_QPAIR_FREE, sizeof(q));
}

static void
connect_attach(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_attach attach = {0};
	int heap_fd = -1, aspace_fd = -1;

	assert(!xnvme_be_upcie_ipc_serve_connect_local(conn));
	assert(!upcie_ipc_conn_attach(conn, 0, &attach, &heap_fd, &aspace_fd));
	if (heap_fd >= 0) {
		close(heap_fd);
	}
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
}

/** Whether the opcodes the controller completed since `from` are `want`, in order */
static int
opcs_since(uint32_t from, const uint8_t *want, uint32_t nwant)
{
	uint32_t n = __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE) - from;

	if (n != nwant) {
		printf("  %u commands reached the controller, expected %u\n", n, nwant);
		return 0;
	}
	for (uint32_t i = 0; i < nwant; ++i) {
		if (g_fake.opcs[from + i] != want[i]) {
			printf("  command %u has opc(0x%02x), expected 0x%02x\n", i,
			       g_fake.opcs[from + i], want[i]);
			return 0;
		}
	}

	return 1;
}

static int
test_ctrlr(struct upcie_ipc_conn *conn)
{
	struct nvme_ipc_ctrlr c = {0};
	int err;

	err = request(conn, &c.hdr, NVME_IPC_OP_CTRLR, sizeof(c));
	if (err || (c.base.cap != g_fake.ctrl.base.cap) || (c.base.cc != g_fake.ctrl.base.cc)) {
		printf("FAILED: CTRLR err(%d) cap(0x%" PRIx64 ") cc(0x%x)\n", err, c.base.cap,
		       c.base.cc);
		return 1;
	}
	printf("PASSED: CTRLR gives the base the controller was opened with\n");

	return 0;
}

static int
test_admin(struct upcie_ipc_conn *conn)
{
	const uint8_t refused[] = {0x00, 0x01, 0x04, 0x05, 0x7C, 0x0C};
	const uint8_t get_features = 0x0A;
	struct nvme_completion cpl = {0};
	uint32_t from = g_fake.nopcs;
	int err;

	err = admin(conn, get_features, &cpl);
	if (err || !opcs_since(from, &get_features, 1) || (cpl.status & 0xFFFE)) {
		printf("FAILED: ADMIN_CMD Get Features err(%d) status(0x%x)\n", err, cpl.status);
		return 1;
	}
	from = g_fake.nopcs;
	for (size_t i = 0; i < sizeof(refused); ++i) {
		err = admin(conn, refused[i], NULL);
		if (err != -EPERM) {
			printf("FAILED: ADMIN_CMD opc(0x%02x) err(%d), expected -EPERM\n",
			       refused[i], err);
			return 1;
		}
	}
	if (!opcs_since(from, NULL, 0)) {
		printf("FAILED: a refused ADMIN_CMD reached the controller\n");
		return 1;
	}
	printf("PASSED: ADMIN_CMD submits Get Features and refuses the queue commands, "
	       "Doorbell Buffer Config and Asynchronous Event Request\n");

	return 0;
}

static int
test_qpair(struct upcie_ipc_conn *conn)
{
	const uint8_t create[] = {0x05, 0x01}, delete[] = {0x00, 0x04};
	uint32_t from = g_fake.nopcs, qid = 0;
	int err;

	err = qpair_alloc(conn, &qid);
	if (err || !qid || !opcs_since(from, create, 2)) {
		printf("FAILED: QPAIR_ALLOC err(%d) qid(%u)\n", err, qid);
		return 1;
	}
	from = g_fake.nopcs;
	err = qpair_free(conn, qid);
	if (err || !opcs_since(from, delete, 2)) {
		printf("FAILED: QPAIR_FREE of qid(%u) err(%d)\n", qid, err);
		return 1;
	}
	err = qpair_free(conn, qid);
	if (err != -ENOENT) {
		printf("FAILED: a second QPAIR_FREE of qid(%u) err(%d), expected -ENOENT\n", qid,
		       err);
		return 1;
	}
	printf("PASSED: QPAIR_ALLOC creates a queue pair and QPAIR_FREE deletes it, once\n");

	return 0;
}

static int
test_release(void)
{
	const uint8_t delete[] = {0x00, 0x04};
	struct upcie_ipc_conn conn = {0};
	uint32_t from, qid = 0;
	int err;

	connect_attach(&conn);
	err = qpair_alloc(&conn, &qid);
	if (err) {
		printf("FAILED: QPAIR_ALLOC err(%d)\n", err);
		return 1;
	}
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);
	if (!opcs_since(from, delete, 2)) {
		printf("FAILED: qid(%u) of a client that disconnected was not deleted\n", qid);
		return 1;
	}
	printf("PASSED: a queue pair held at disconnect is deleted on the client's behalf\n");

	return 0;
}

static int
test_admin_timeout(struct upcie_ipc_conn *conn)
{
	int err;

	g_fake.mute = 1;
	err = admin(conn, 0x0A, NULL);
	if (err != -ETIMEDOUT) {
		printf("FAILED: an ADMIN_CMD without a completion err(%d), expected -ETIMEDOUT\n",
		       err);
		return 1;
	}
	printf("PASSED: an ADMIN_CMD without a completion returns -ETIMEDOUT\n");

	return 0;
}

int
main(void)
{
	struct upcie_ipc_conn conn = {0};
	int failed = 0;

	rte_up();
	fake_up();

	assert(!xnvme_be_upcie_ipc_serve_local_start());
	assert(xnvme_be_upcie_ipc_serve_ctrlr_add(&g_fake.ctrl, URI) == 0);

	connect_attach(&conn);
	failed += test_ctrlr(&conn);
	failed += test_admin(&conn);
	failed += test_qpair(&conn);
	failed += test_release();
	// Last: the controller is failed after it, for every client
	failed += test_admin_timeout(&conn);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	xnvme_be_upcie_ipc_serve_stop();
	g_fake.stop = 1;
	pthread_join(g_fake.thread, NULL);

	return failed ? 1 : 0;
}
