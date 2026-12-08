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
 * - the server enables the SMART / Health critical warnings and keeps an Asynchronous Event
 *   Request in flight, which the thread holds until the case completes it; the server then reads
 *   the log page the event names, submits the request again, and sends the client
 *   NVME_IPC_OP_ASYNC_EVENT, both when the event completes during a request of the client and
 *   when it completes while the admin queue is idle;
 * - the client of xnvme_be_upcie_ipc_client_init_connection() queues the event for
 *   xnvme_be_upcie_ipc_client_event_get(), and the descriptor of
 *   xnvme_be_upcie_ipc_client_event_fd() polls readable while it waits;
 * - an admin command the controller does not complete within the admin timeout returns -ETIMEDOUT.
 *
 * No device is needed.
 */
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mman.h>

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
	uint8_t opcs[1024];      ///< The opcodes completed, in order
	volatile uint32_t nopcs; ///< How many of 'opcs' are set
	uint16_t head;           ///< The next submission queue entry to take
	uint16_t cq_tail;
	uint8_t phase;
	uint32_t aec;          ///< Command Dword 11 of the last Set Features
	volatile int aer_held; ///< Whether an Asynchronous Event Request waits for an event
	uint16_t aer_cid;      ///< Its cid
	volatile int aer_post; ///< Set to complete it with aer_cdw0; cleared once completed
	uint32_t aer_cdw0;
	int cfg; ///< Configuration space, a memfd; ctrl's config_fd is a dup of it
} g_fake;

#define LOG_FILL 0xA5 ///< The byte a Get Log Page fills the page with

/** Complete the command of `cid` with `cdw0`, as the controller posts a completion */
static void
fake_post(struct fake *f, uint16_t cid, uint32_t cdw0)
{
	volatile struct nvme_completion *cpl =
		&((struct nvme_completion *)f->ctrl.aq.cq)[f->cq_tail];

	cpl->cdw0 = cdw0;
	cpl->sqhd = f->head;
	cpl->sqid = 0;
	cpl->cid = cid;
	__atomic_store_n(&cpl->status, f->phase, __ATOMIC_RELEASE);
	f->cq_tail = (f->cq_tail + 1) % AQ_DEPTH;
	if (!f->cq_tail) {
		f->phase ^= 1;
	}
}

/** Write the log page a Get Log Page asks for, through its PRP1 into the heap */
static void
fake_log(const struct nvme_command *cmd)
{
	struct dmamem_heap *heap = &g_upcie_rte.mem.heap;
	size_t nbytes = (size_t)((cmd->cdw10 >> 16) + 1) * 4;

	memset(dmamem_heap_at_va(heap, cmd->prp1 - dmamem_heap_at_iova(heap, 0)), LOG_FILL,
	       nbytes);
}

/**
 * CC.EN shows in CSTS.RDY, and CC.SHN in CSTS.SHST as complete. A change of CC.EN resets the
 * controller, which then holds no command and takes the admin queue from its first entry.
 */
static void
fake_cc(struct fake *f)
{
	uint32_t cc = __atomic_load_n((uint32_t *)(f->bar0 + 0x14), __ATOMIC_ACQUIRE);
	uint32_t csts = __atomic_load_n((uint32_t *)(f->bar0 + 0x1C), __ATOMIC_ACQUIRE);
	uint32_t want = (csts & ~0xDU) | (cc & 0x1) | ((cc & (0x3 << 14)) ? (0x2 << 2) : 0);

	if ((cc & 0x1) != (csts & 0x1)) {
		f->head = 0;
		f->cq_tail = 0;
		f->phase = 1;
		f->aer_held = 0;
		__atomic_store_n((uint32_t *)(f->bar0 + NVME_REG_SQ0TDBL), 0, __ATOMIC_RELEASE);
	}
	if (want != csts) {
		__atomic_store_n((uint32_t *)(f->bar0 + 0x1C), want, __ATOMIC_RELEASE);
	}
}

static void *
fake_main(void *arg)
{
	struct fake *f = arg;
	struct nvme_command *sq = f->ctrl.aq.sq;

	while (!f->stop) {
		uint32_t tail;

		fake_cc(f);
		tail = __atomic_load_n((uint32_t *)(f->bar0 + NVME_REG_SQ0TDBL), __ATOMIC_ACQUIRE);

		if (__atomic_load_n(&f->aer_post, __ATOMIC_ACQUIRE) && f->aer_held && !f->mute) {
			f->aer_held = 0;
			fake_post(f, f->aer_cid, f->aer_cdw0);
			__atomic_store_n(&f->aer_post, 0, __ATOMIC_RELEASE);
		}
		if ((tail == f->head) || f->mute) {
			usleep(100);
			continue;
		}
		while (f->head != tail) {
			struct nvme_command *cmd = &sq[f->head];

			f->head = (f->head + 1) % AQ_DEPTH;
			if (f->nopcs < sizeof(f->opcs)) {
				f->opcs[f->nopcs] = cmd->opc;
				__atomic_store_n(&f->nopcs, f->nopcs + 1, __ATOMIC_RELEASE);
			}
			switch (cmd->opc) {
			case 0x0C: ///< Asynchronous Event Request, completed by the case
				f->aer_held = 1;
				f->aer_cid = cmd->cid;
				continue;
			case 0x09: ///< Set Features
				f->aec = cmd->cdw11;
				break;
			case 0x02: ///< Get Log Page
				fake_log(cmd);
				break;
			}
			fake_post(f, cmd->cid, 0);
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

	/* Mapped, as a removal unmaps it */
	g_fake.bar0 = mmap(NULL, BAR0_NBYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
			   -1, 0);
	assert(g_fake.bar0 != MAP_FAILED);
	ctrl->base.cap = (uint64_t)MQES | (1ULL << 24); // CAP.TO of 500 ms, CAP.DSTRD 0
	ctrl->base.cc = (6U << 16) | (4U << 20);        // CC.IOSQES 64 bytes, CC.IOCQES 16
	ctrl->base.admin_timeout_ms = ADMIN_TIMEOUT_MS;
	ctrl->base.nsqa = 4;
	ctrl->base.ncqa = 4;
	nvme_qid_bitmap_init(ctrl->qids);
	*(volatile uint64_t *)g_fake.bar0 = ctrl->base.cap;

	ctrl->dev.backend = UPCIE_IPC_BACKEND_UIO;
	ctrl->dev.device_fd = -1;
	/* DEVICE_RESET sets Bus Master Enable in the Command register, at offset 4 */
	g_fake.cfg = memfd_create("config", 0);
	assert((g_fake.cfg >= 0) && !ftruncate(g_fake.cfg, 256));
	assert(pwrite(g_fake.cfg, &(uint16_t){0x0006}, sizeof(uint16_t), 4) == sizeof(uint16_t));
	ctrl->dev.config_fd = dup(g_fake.cfg);
	assert(ctrl->dev.config_fd >= 0);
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
	ctrl->aq_alive = 1;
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

/** The events the client was sent */
static struct events {
	struct nvme_ipc_async_event ev[4];
	int n;
	int nreset;          ///< The NVME_IPC_OP_CTRLR_RESET notices
	uint32_t generation; ///< That of the last of them
	uint32_t device[4];  ///< The UPCIE_IPC_DEVICE_EVENT_* of the device events
	int ndevice;
} g_events;

static void
on_notice(void *XNVME_UNUSED(arg), const struct upcie_ipc_hdr *msg)
{
	const struct nvme_ipc_hdr *h = (const void *)msg;

	if ((msg->op == UPCIE_IPC_OP_DEVICE_EVENT) &&
	    (msg->nbytes >= sizeof(struct upcie_ipc_device_event))) {
		if (g_events.ndevice < 4) {
			g_events.device[g_events.ndevice] =
				((const struct upcie_ipc_device_event *)msg)->event;
		}
		g_events.ndevice += 1;
		return;
	}
	if ((msg->op == UPCIE_IPC_OP_DOMAIN) &&
	    (msg->nbytes >= sizeof(struct nvme_ipc_ctrlr_reset)) &&
	    (h->op == NVME_IPC_OP_CTRLR_RESET)) {
		g_events.nreset += 1;
		g_events.generation = ((const struct nvme_ipc_ctrlr_reset *)msg)->generation;
		return;
	}
	if ((msg->op != UPCIE_IPC_OP_DOMAIN) ||
	    (msg->nbytes < offsetof(struct nvme_ipc_async_event, log)) ||
	    (h->op != NVME_IPC_OP_ASYNC_EVENT)) {
		return;
	}
	if (g_events.n < 4) {
		memcpy(&g_events.ev[g_events.n], msg,
		       XNVME_MIN(msg->nbytes, sizeof(g_events.ev[0])));
	}
	g_events.n += 1;
}

/** Have the controller complete the Asynchronous Event Request it holds */
static void
fake_event(uint32_t cdw0)
{
	g_fake.aer_cdw0 = cdw0;
	__atomic_store_n(&g_fake.aer_post, 1, __ATOMIC_RELEASE);
	while (__atomic_load_n(&g_fake.aer_post, __ATOMIC_ACQUIRE)) {
		usleep(100);
	}
}

/**
 * Wait until the controller holds an Asynchronous Event Request again; nothing waits for its
 * completion, so the server's request may return before the thread takes it
 */
static int
fake_held(void)
{
	for (int i = 0; (i < 10000) && !g_fake.aer_held; ++i) {
		usleep(100);
	}

	return g_fake.aer_held;
}

/** Whether the one event sent is `cdw0`, with `nbytes` of the log page as the thread wrote it */
static int
event_is(uint32_t cdw0, uint32_t nbytes)
{
	const struct nvme_ipc_async_event *ev = &g_events.ev[0];

	const uint32_t msg_nbytes = offsetof(struct nvme_ipc_async_event, log) + nbytes;

	/* The notice carries the log read and no more, so a client of the base length takes
	 * every event but one with the Changed Namespace List */
	if ((g_events.n != 1) || (ev->hdr.hdr.dev_index != 0) || (ev->cdw0 != cdw0) ||
	    (ev->log_nbytes != nbytes) || (ev->hdr.hdr.nbytes != msg_nbytes)) {
		printf("  %d events; the first cdw0(0x%x) log_nbytes(%u) nbytes(%u), expected one "
		       "with cdw0(0x%x) log_nbytes(%u) nbytes(%u)\n",
		       g_events.n, ev->cdw0, ev->log_nbytes, ev->hdr.hdr.nbytes, cdw0, nbytes,
		       msg_nbytes);
		return 0;
	}
	for (uint32_t i = 0; i < nbytes; ++i) {
		if (ev->log[i] != LOG_FILL) {
			printf("  log[%u] is 0x%02x, expected 0x%02x\n", i, ev->log[i], LOG_FILL);
			return 0;
		}
	}

	return 1;
}

/** Whether the opcodes the controller completed since `from` are `want`, in order */
static int
opcs_since(uint32_t from, const uint8_t *want, uint32_t nwant)
{
	uint32_t n = __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE) - from;

	if (n != nwant) {
		printf("  %u commands reached the controller, expected %u:", n, nwant);
		for (uint32_t i = 0; i < n; ++i) {
			printf(" 0x%02x", g_fake.opcs[from + i]);
		}
		printf("\n");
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
test_aer_start(void)
{
	/* Identify, Get Features, Set Features and the Asynchronous Event Request */
	const uint8_t start[] = {0x06, 0x0A, 0x09, 0x0C};

	if (!fake_held() || !opcs_since(0, start, sizeof(start)) ||
	    ((g_fake.aec & 0xFF) != 0xFF)) {
		printf("FAILED: at ctrlr_add, Set Features AEC(0x%x), request held(%d)\n",
		       g_fake.aec, g_fake.aer_held);
		return 1;
	}
	printf("PASSED: the server enables the critical warnings and submits an Asynchronous "
	       "Event Request\n");

	return 0;
}

static int
test_aer_in_request(struct upcie_ipc_conn *conn)
{
	/* The client's Get Features, then the server's Get Log Page and Asynchronous Event Request
	 */
	const uint8_t want[] = {0x0A, 0x02, 0x0C};
	const uint32_t cdw0 = (0x02U << 16) | 0x01U; ///< SMART / Health status, its log page
	uint32_t from;
	int err;

	memset(&g_events, 0, sizeof(g_events));
	fake_event(cdw0);
	from = g_fake.nopcs;
	err = admin(conn, 0x0A, NULL);
	if (err || !fake_held() || !opcs_since(from, want, sizeof(want)) || !event_is(cdw0, 512)) {
		printf("FAILED: an event completing in a request; err(%d)\n", err);
		return 1;
	}
	printf("PASSED: an event that completes during a request is sent with its log page\n");

	return 0;
}

static int
test_aer_idle(struct upcie_ipc_conn *conn)
{
	const uint8_t want[] = {0x02, 0x0C};
	const uint8_t resubmit = 0x0C;
	const uint32_t changed = (0x04U << 16) | 0x02U; ///< Notice, Changed Namespace List
	const uint32_t other = (0x0DU << 16) | 0x02U;   ///< Notice, a page the client reads itself
	uint32_t from;
	int err;

	memset(&g_events, 0, sizeof(g_events));
	fake_event(changed);
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_poll();
	err = upcie_ipc_conn_alive(conn);
	if (err || !fake_held() || !opcs_since(from, want, sizeof(want)) ||
	    !event_is(changed, 4096)) {
		printf("FAILED: an event completing while idle; err(%d)\n", err);
		return 1;
	}

	memset(&g_events, 0, sizeof(g_events));
	fake_event(other);
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_poll();
	err = upcie_ipc_conn_alive(conn);
	if (err || !fake_held() || !opcs_since(from, &resubmit, 1) || !event_is(other, 0)) {
		printf("FAILED: an event of a log page the server does not read; err(%d)\n", err);
		return 1;
	}
	printf("PASSED: an event that completes while idle is sent at the next poll, and without "
	       "a log page the server does not read\n");

	return 0;
}

/** Whether `fd` polls readable */
static int
readable(int fd)
{
	struct pollfd pfd = {.fd = fd, .events = POLLIN};

	return poll(&pfd, 1, 0) == 1;
}

/** Whether `ev` is an ASYNC event of `cdw0` with `nbytes` of the log page the thread wrote */
static int
dev_event_is(const struct xnvme_dev_event *ev, uint32_t cdw0, uint32_t nbytes)
{
	if ((ev->kind != XNVME_DEV_EVENT_ASYNC) || (ev->cdw0 != cdw0) ||
	    (ev->log_nbytes != nbytes) || (nbytes && (ev->log[nbytes - 1] != LOG_FILL))) {
		printf("  kind(%u) cdw0(0x%x) log_nbytes(%u), expected ASYNC cdw0(0x%x) "
		       "log_nbytes(%u)\n",
		       ev->kind, ev->cdw0, ev->log_nbytes, cdw0, nbytes);
		return 0;
	}

	return 1;
}

/*
 * The client of libxnvme: a process serving itself takes events with event_get alone, and a
 * client of homi polls the descriptor of event_fd, which this process stands in for by clearing
 * self_served while it asks for one
 */
static int
test_client_events(void)
{
	const uint32_t smart = (0x02U << 16) | 0x01U;
	const uint32_t changed = (0x04U << 16) | 0x02U;
	struct xnvme_dev_event ev = {0};
	int err, fd, failed = 0;

	g_upcie_rte.self_served = 1;
	err = xnvme_be_upcie_ipc_client_init_connection(0, URI, NULL);
	if (err) {
		printf("FAILED: xnvme_be_upcie_ipc_client_init_connection(); err(%d)\n", err);
		g_upcie_rte.self_served = 0;
		return 1;
	}

	fd = xnvme_be_upcie_ipc_client_event_fd(0);
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if ((fd != -ENOTSUP) || (err != -EAGAIN)) {
		printf("FAILED: serving itself, event_fd(%d) and event_get(%d) before an event\n",
		       fd, err);
		failed = 1;
	}

	fake_event(smart);
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && (err || !fake_held() || !dev_event_is(&ev, smart, 512))) {
		printf("FAILED: serving itself, event_get(%d) of an event\n", err);
		failed = 1;
	}

	g_upcie_rte.self_served = 0;
	fd = xnvme_be_upcie_ipc_client_event_fd(0);
	if (!failed && ((fd < 0) || readable(fd))) {
		printf("FAILED: event_fd(%d) without an event\n", fd);
		failed = 1;
	}
	fake_event(changed);
	xnvme_be_upcie_ipc_serve_poll();
	if (!failed && !readable(fd)) {
		printf("FAILED: event_fd(%d) does not poll readable with an event waiting\n", fd);
		failed = 1;
	}
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && (err || !fake_held() || !dev_event_is(&ev, changed, 4096))) {
		printf("FAILED: event_get(%d) of an event the descriptor told of\n", err);
		failed = 1;
	}
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && ((err != -EAGAIN) || readable(fd))) {
		printf("FAILED: once taken, event_get(%d), the descriptor readable(%d)\n", err,
		       readable(fd));
		failed = 1;
	}

	g_upcie_rte.self_served = 1;
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if (!failed) {
		printf("PASSED: the client queues each event for event_get, and event_fd polls "
		       "readable while one waits\n");
	}

	return failed;
}

/*
 * An open that fails after the attach, here at mapping BAR0, which the fake's device cannot
 * export, detaches again: the controller's event queue is gone with the attachment
 */
static int
test_client_attach_undone(void)
{
	struct xnvme_be_upcie_ctrlr ctrlr = {0};
	struct xnvme_dev_event ev;
	int err, got;

	g_upcie_rte.self_served = 1;
	err = xnvme_be_upcie_ipc_client_init_connection(0, URI, &ctrlr);
	got = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if (!err || ctrlr.attached || (got != -ENOTCONN)) {
		printf("FAILED: an open failing after the attach; err(%d) attached(%d) "
		       "event_get(%d), expected -ENOTCONN\n",
		       err, ctrlr.attached, got);
		return 1;
	}
	printf("PASSED: an open failing after the attach detaches again; err(%d)\n", err);

	return 0;
}

/** Whether the client was sent the one device event `event` */
static int
device_event_is(uint32_t event)
{
	if ((g_events.ndevice != 1) || (g_events.device[0] != event)) {
		printf("  %d device events; the first %u, expected one of %u\n", g_events.ndevice,
		       g_events.device[0], event);
		return 0;
	}

	return 1;
}

/*
 * In a child process, since a failed controller stays failed: CSTS.CFS set, the server marks
 * the controller failed when it polls, and the client is told
 */
static int
test_csts_fatal(struct upcie_ipc_conn *conn)
{
	int status = 0;
	pid_t pid;

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		volatile uint32_t *csts = (volatile uint32_t *)(g_fake.bar0 + 0x1C);
		struct nvme_completion cpl = {0};
		int err;

		memset(&g_events, 0, sizeof(g_events));
		*csts |= 0x2; // CSTS.CFS
		xnvme_be_upcie_ipc_serve_poll();
		upcie_ipc_conn_alive(conn);
		err = !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED) || !admin(conn, 0x06, &cpl);
		fflush(stdout);
		_exit(err);
	}
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("FAILED: a controller with CSTS.CFS set is failed, and its clients told\n");
		return 1;
	}
	printf("PASSED: a controller with CSTS.CFS set is failed, and its clients told\n");

	return 0;
}

/*
 * In a child process, where no fake completes a command: a QPAIR_ALLOC whose create does not
 * complete keeps the qid, since a late create would still land in the queues, and fails the
 * controller, since a late completion would answer the next command
 */
static int
test_qpair_create_timeout(struct upcie_ipc_conn *conn)
{
	int status = 0;
	pid_t pid;

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		uint64_t before[NVME_QID_BITMAP_WORDS];
		uint32_t qid = 0;
		int err, kept;

		memcpy(before, g_fake.ctrl.qids, sizeof(before));
		memset(&g_events, 0, sizeof(g_events));
		err = qpair_alloc(conn, &qid);
		upcie_ipc_conn_alive(conn);
		kept = memcmp(before, g_fake.ctrl.qids, sizeof(before)) != 0;
		if ((err != -ETIMEDOUT) || !kept) {
			printf("  err(%d) qid kept(%d), expected -ETIMEDOUT and kept\n", err,
			       kept);
		}
		fflush(stdout);
		_exit((err != -ETIMEDOUT) || !kept ||
		      !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED));
	}
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("FAILED: a queue pair create that does not complete keeps the qid and "
		       "fails "
		       "the controller\n");
		return 1;
	}
	printf("PASSED: a queue pair create that does not complete keeps the qid and fails the "
	       "controller\n");

	return 0;
}

/*
 * DEVICE_RESET resets the controller and sets it up again: the client is sent
 * NVME_IPC_OP_CTRLR_RESET, the queue pair it held is lost and handed back with QPAIR_FREE without
 * a delete command, a new one is created, and the server holds an Asynchronous Event Request
 * again
 */
static int
test_reset(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_hdr reset = {
		.op = UPCIE_IPC_OP_DEVICE_RESET, .nbytes = sizeof(reset), .dev_index = 0};
	struct nvme_completion cpl = {0};
	uint32_t qid = 0, again = 0, before;
	int err, freed, alloced, deleted = 0, held;

	memset(&g_events, 0, sizeof(g_events));
	err = qpair_alloc(conn, &qid);
	if (err) {
		printf("FAILED: QPAIR_ALLOC before the reset; err(%d)\n", err);
		return 1;
	}

	err = upcie_ipc_conn_request(conn, &reset, sizeof(reset), NULL, 0, NULL, NULL);
	upcie_ipc_conn_alive(conn);
	g_fake.ctrl.base.admin_timeout_ms = ADMIN_TIMEOUT_MS;

	before = __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE);
	freed = qpair_free(conn, qid);
	for (uint32_t i = before; i < __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE); ++i) {
		deleted += (g_fake.opcs[i] == 0x00) || (g_fake.opcs[i] == 0x04);
	}
	alloced = qpair_alloc(conn, &again);
	if (!alloced) {
		qpair_free(conn, again);
	}
	held = fake_held();

	if (err || (g_events.nreset != 1) || (g_events.generation != 1) || freed || deleted ||
	    alloced || !held || admin(conn, 0x0A, &cpl)) {
		printf("FAILED: DEVICE_RESET; err(%d) notices(%d) generation(%u) free(%d) "
		       "deletes(%d) alloc(%d) aer held(%d)\n",
		       err, g_events.nreset, g_events.generation, freed, deleted, alloced, held);
		return 1;
	}
	printf("PASSED: DEVICE_RESET sets the controller up again and the client hands back its "
	       "lost queue pair\n");

	return 0;
}

static int
test_admin_timeout(struct upcie_ipc_conn *conn)
{
	int err;

	memset(&g_events, 0, sizeof(g_events));
	g_fake.mute = 1;
	err = admin(conn, 0x0A, NULL);
	upcie_ipc_conn_alive(conn);
	if ((err != -ETIMEDOUT) || !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED)) {
		printf("FAILED: an ADMIN_CMD without a completion err(%d), expected -ETIMEDOUT "
		       "and the controller failed\n",
		       err);
		return 1;
	}
	printf("PASSED: an ADMIN_CMD without a completion returns -ETIMEDOUT and fails the "
	       "controller\n");

	return 0;
}

/*
 * The kernel asks the device back: the clients are told, the device is closed, and the
 * controller takes no more commands. Removing it again does nothing.
 */
static int
test_ctrlr_gone(struct upcie_ipc_conn *conn)
{
	/* nvme_controller_close() zeroes the controller, and frees the request pool only of an
	 * admin queue that a reset set up; the fake allocated these */
	struct nvme_command *sq = g_fake.ctrl.aq.sq;
	struct nvme_completion *cq = g_fake.ctrl.aq.cq;
	struct nvme_request_pool *rpool = g_fake.ctrl.aq_alive ? NULL : g_fake.ctrl.aq.rpool;
	struct nvme_completion cpl = {0};
	int err, again;

	/* The fake reads BAR0, which the removal unmaps */
	g_fake.stop = 1;
	pthread_join(g_fake.thread, NULL);

	memset(&g_events, 0, sizeof(g_events));
	err = xnvme_be_upcie_ipc_serve_ctrlr_gone(0);
	free(sq);
	free(cq);
	free(rpool);
	upcie_ipc_conn_alive(conn);
	again = xnvme_be_upcie_ipc_serve_ctrlr_gone(0);
	if (err || again || !g_fake.ctrl.removed || g_fake.ctrl.dev.func.bars[0].region ||
	    !device_event_is(UPCIE_IPC_DEVICE_EVENT_REMOVED) || !admin(conn, 0x06, &cpl)) {
		printf("FAILED: removing a controller; err(%d) again(%d) removed(%d)\n", err,
		       again, g_fake.ctrl.removed);
		return 1;
	}
	printf("PASSED: a removed controller is closed, takes no commands, and its clients are "
	       "told\n");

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
	conn.notice = on_notice;
	failed += test_aer_start();
	failed += test_ctrlr(&conn);
	failed += test_admin(&conn);
	failed += test_qpair(&conn);
	failed += test_release();
	failed += test_aer_in_request(&conn);
	failed += test_aer_idle(&conn);
	failed += test_client_events();
	failed += test_client_attach_undone();
	failed += test_csts_fatal(&conn);
	failed += test_qpair_create_timeout(&conn);
	failed += test_reset(&conn);
	// The controller is failed after it, for every client
	failed += test_admin_timeout(&conn);
	// Last: it stops the fake and removes the controller
	failed += test_ctrlr_gone(&conn);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	xnvme_be_upcie_ipc_serve_stop();
	close(g_fake.cfg);

	return failed ? 1 : 0;
}
