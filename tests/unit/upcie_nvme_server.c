// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The NVMe domain of nvme_server.h, where no controller is touched
 *
 * A controller that was never opened stands in for one: the checks of each
 * command, the status blob, and a reset with the queue pairs it drops, the
 * qids it keeps and the notice it sends, by calling the domain's callbacks as
 * the base does.
 */
#include <xnvme_be_upcie.h>

static int g_resets;    ///< Calls of fake_reset()
static int g_reset_err; ///< What fake_reset() returns

static int
fake_reset(void *UPCIE_UNUSED(arg), uint32_t UPCIE_UNUSED(dev_index),
	   struct nvme_controller *UPCIE_UNUSED(ctrlr))
{
	g_resets += 1;
	return g_reset_err;
}

struct fixture {
	struct upcie_server srv;
	struct nvme_server ns;
	struct nvme_controller ctrlr;
	struct upcie_server_conn *a, *b; ///< a is attached to the controller, b is not
	int sv_a[2], sv_b[2];
};

static struct upcie_server_conn *
conn_of(struct upcie_server *srv, int sock)
{
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (srv->conns[i].sock == sock) {
			return &srv->conns[i];
		}
	}
	return NULL;
}

static int
fixture_init(struct fixture *f)
{
	memset(f, 0, sizeof(*f));
	if (upcie_server_init(&f->srv) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, f->sv_a) ||
	    upcie_server_adopt(&f->srv, f->sv_a[0]) ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, f->sv_b) ||
	    upcie_server_adopt(&f->srv, f->sv_b[0])) {
		return -1;
	}
	// Described as uio describes a function, which needs no descriptor
	upcie_device_init(&f->ctrlr.dev);
	f->ctrlr.dev.backend = UPCIE_IPC_BACKEND_UIO;
	f->ctrlr.base.nsqa = 8;
	f->ctrlr.base.ncqa = 8;
	nvme_qid_bitmap_init(f->ctrlr.qids);
	nvme_server_init(&f->ns, &f->srv, NULL);
	if (nvme_server_ctrlr_add(&f->ns, &f->ctrlr) != 0) {
		return -1;
	}
	f->a = conn_of(&f->srv, f->sv_a[0]);
	f->b = conn_of(&f->srv, f->sv_b[0]);
	f->a->devs = 1;

	return (f->a && f->b) ? 0 : -1;
}

static void
fixture_term(struct fixture *f)
{
	upcie_server_term(&f->srv);
	nvme_server_term(&f->ns);
	close(f->sv_a[1]);
	close(f->sv_b[1]);
}

/**
 * Send a domain command as the base gives it to handle, in a buffer of
 * buf_nbytes
 */
static int
domain(struct fixture *f, struct upcie_server_conn *conn, void *msg, uint32_t op, uint32_t nbytes,
       uint32_t dev_index)
{
	struct nvme_ipc_hdr *hdr = msg;

	hdr->hdr.op = UPCIE_IPC_OP_DOMAIN;
	hdr->hdr.nbytes = nbytes;
	hdr->hdr.dev_index = dev_index;
	hdr->op = op;

	return nvme_server_handle(&f->ns, conn, &hdr->hdr, 256, NULL, 0, NULL, NULL);
}

/**
 * Commands are checked before the controller is touched
 */
static int
test_commands_are_checked(void)
{
	static struct fixture f;
	union {
		struct nvme_ipc_hdr hdr;
		struct nvme_ipc_ctrlr ctrlr;
		struct nvme_ipc_admin_cmd admin;
		struct nvme_ipc_qpair_alloc alloc;
		struct nvme_ipc_qpair_free free;
		uint8_t buf[256];
	} m;
	int ret = -1, err;

	if (fixture_init(&f)) {
		return -1;
	}
	if (strcmp(f.srv.domain.name, "nvme 1")) {
		printf("# FAILED: domain name(%s)\n", f.srv.domain.name);
		goto out;
	}

	memset(&m, 0, sizeof(m));
	f.ctrlr.base.cap = 0x1234;
	err = domain(&f, f.a, &m, NVME_IPC_OP_CTRLR, sizeof(m.hdr), 0);
	if ((err != (int)sizeof(m.ctrlr)) || (m.ctrlr.base.cap != 0x1234) ||
	    (m.ctrlr.base.nsqa != 8)) {
		printf("# FAILED: CTRLR; err(%d)\n", err);
		goto out;
	}

	struct {
		const char *what;
		struct upcie_server_conn *conn;
		uint32_t op, nbytes, dev_index;
		uint8_t opc;
		uint16_t depth, qid;
		int mediated, want;
	} cases[] = {
		{"short", f.a, NVME_IPC_OP_CTRLR, sizeof(struct upcie_ipc_hdr), 0, 0, 0, 0, 0,
		 -EINVAL},
		{"unknown op", f.a, 99, sizeof(m.hdr), 0, 0, 0, 0, 0, -ENOSYS},
		{"no such controller", f.a, NVME_IPC_OP_CTRLR, sizeof(m.hdr), 1, 0, 0, 0, 0,
		 -ENODEV},
		{"not attached", f.b, NVME_IPC_OP_CTRLR, sizeof(m.hdr), 0, 0, 0, 0, 0, -EPERM},
		{"short admin", f.a, NVME_IPC_OP_ADMIN_CMD, sizeof(m.hdr), 0, 0x06, 0, 0, 0,
		 -EINVAL},
		{"create cq", f.a, NVME_IPC_OP_ADMIN_CMD, sizeof(m.admin), 0, 0x05, 0, 0, 0,
		 -EPERM},
		{"delete sq", f.a, NVME_IPC_OP_ADMIN_CMD, sizeof(m.admin), 0, 0x00, 0, 0, 0,
		 -EPERM},
		{"doorbell buffer", f.a, NVME_IPC_OP_ADMIN_CMD, sizeof(m.admin), 0, 0x7C, 0, 0, 0,
		 -EPERM},
		{"mediated admin", f.a, NVME_IPC_OP_ADMIN_CMD, sizeof(m.admin), 0, 0x06, 0, 0, 1,
		 -EPERM},
		{"mediated qpair", f.a, NVME_IPC_OP_QPAIR_ALLOC, sizeof(m.alloc), 0, 0, 64, 0, 1,
		 -EPERM},
		{"mediated qpair placed", f.a, NVME_IPC_OP_QPAIR_ALLOC, sizeof(m.alloc), 0, 0, 64,
		 0, 1, -EPERM},
		{"mediated free", f.a, NVME_IPC_OP_QPAIR_FREE, sizeof(m.free), 0, 0, 0, 1, 1,
		 -EPERM},
		{"depth 1", f.a, NVME_IPC_OP_QPAIR_ALLOC, sizeof(m.alloc), 0, 0, 1, 0, 0, -EINVAL},
		{"short alloc", f.a, NVME_IPC_OP_QPAIR_ALLOC, sizeof(m.hdr), 0, 0, 64, 0, 0,
		 -EINVAL},
		{"free qid 0", f.a, NVME_IPC_OP_QPAIR_FREE, sizeof(m.free), 0, 0, 0, 0, 0,
		 -ENOENT},
		{"free unheld", f.a, NVME_IPC_OP_QPAIR_FREE, sizeof(m.free), 0, 0, 0, 3, 0,
		 -ENOENT},
		{"free beyond", f.a, NVME_IPC_OP_QPAIR_FREE, sizeof(m.free), 0, 0, 0, 9, 0,
		 -ENOENT},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		memset(&m, 0, sizeof(m));
		m.admin.cmd.opc = cases[i].opc;
		if (cases[i].op == NVME_IPC_OP_QPAIR_ALLOC) {
			m.alloc.depth = cases[i].depth;
		}
		if (cases[i].op == NVME_IPC_OP_QPAIR_FREE) {
			m.free.qid = cases[i].qid;
		}
		cases[i].conn->mediated = cases[i].mediated;
		err = domain(&f, cases[i].conn, &m, cases[i].op, cases[i].nbytes,
			     cases[i].dev_index);
		cases[i].conn->mediated = 0;
		if (err != cases[i].want) {
			printf("# FAILED: %s; err(%d) want(%d)\n", cases[i].what, err,
			       cases[i].want);
			goto out;
		}
	}

	// A mediated client may read what the controller was opened with
	f.a->mediated = 1;
	err = domain(&f, f.a, &m, NVME_IPC_OP_CTRLR, sizeof(m.hdr), 0);
	f.a->mediated = 0;
	if (err != (int)sizeof(m.ctrlr)) {
		printf("# FAILED: mediated CTRLR; err(%d)\n", err);
		goto out;
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

/**
 * A queue placed off a memory page of the controller's is refused before the
 * controller is touched, and its region is not left held
 */
static int
test_a_placed_queue_starts_on_a_page(void)
{
	static struct fixture f;
	struct nvme_ipc_qpair_alloc at;
	struct upcie_server_map *map;
	uint64_t region;
	int ret = -1, err;
	const struct {
		const char *what;
		uint64_t sq_offset, cq_offset;
	} cases[] = {
		{"cq within a page", 0, 2048},
		{"sq within a page", 512, 8192},
	};

	if (fixture_init(&f)) {
		return -1;
	}
	map = upcie_server_map_add(f.a, UPCIE_IPC_MAP_KIND_HOST_FD, 0x10000000ULL, 1 << 20);
	if (!map) {
		goto out;
	}
	region = upcie_server_region_set(
		f.a, map, UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		memset(&at, 0, sizeof(at));
		at.sq.region = cases[i].sq_offset ? region : NVME_IPC_QUEUE_IN_HEAP;
		at.sq.offset = cases[i].sq_offset;
		at.cq.region = region;
		at.cq.offset = cases[i].cq_offset;
		at.depth = 32;
		err = domain(&f, f.a, &at, NVME_IPC_OP_QPAIR_ALLOC, sizeof(at), 0);
		if ((err != -EINVAL) || (map->region_state & UPCIE_SERVER_REGION_HELD_MASK)) {
			printf("# FAILED: %s; err(%d) state(0x%" PRIx64 ")\n", cases[i].what, err,
			       map->region_state);
			goto out;
		}
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

static uint64_t
held_count(const struct upcie_server_map *map)
{
	return map->region_state & UPCIE_SERVER_REGION_HELD_MASK;
}

/**
 * A hold checks the command, holds the regions of the placed queues at the
 * addresses the controller reaches them, and lets go of them on unhold, and
 * of the first when the second fails
 */
static int
test_a_hold_is_checked_and_let_go(void)
{
	static struct fixture f;
	struct nvme_server_qpair_hold hold;
	struct nvme_ipc_qpair_alloc at;
	struct nvme_ipc_qpair_alloc q;
	struct upcie_server_map *map, *other;
	uint64_t mapped;
	int ret = -1, err;

	if (fixture_init(&f)) {
		return -1;
	}
	map = upcie_server_map_add(f.a, UPCIE_IPC_MAP_KIND_HOST_FD, 0x10000000ULL, 1 << 20);
	if (!map) {
		goto out;
	}
	memset(&at, 0, sizeof(at));
	at.sq.region = upcie_server_region_set(
		f.a, map, UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
	at.cq.region = at.sq.region;
	mapped = at.sq.region;
	at.hdr.hdr.nbytes = sizeof(at);
	at.sq.offset = 8192;
	at.cq.offset = 4096;
	at.depth = 32;

	memset(&q, 0, sizeof(q));
	q.hdr.hdr.nbytes = sizeof(q);
	q.depth = 1;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &q.hdr.hdr, &hold);
	q.depth = 16;
	q.hdr.hdr.nbytes = sizeof(q) - 1;
	if ((err != -EINVAL) ||
	    (nvme_server_qpair_hold(&f.ns, f.a, 0, &q.hdr.hdr, &hold) != -EINVAL)) {
		printf("# FAILED: a depth below 2 or a short command; err(%d)\n", err);
		goto out;
	}
	q.hdr.hdr.nbytes = sizeof(q);
	q.flags = 1;
	q.sq.offset = 4096;
	if (nvme_server_qpair_hold(&f.ns, f.a, 0, &q.hdr.hdr, &hold) != -EINVAL) {
		printf("# FAILED: flags set\n");
		goto out;
	}
	q.flags = 0;
	if (nvme_server_qpair_hold(&f.ns, f.a, 0, &q.hdr.hdr, &hold) != -EINVAL) {
		printf("# FAILED: a queue in the heap at an offset\n");
		goto out;
	}
	q.sq.offset = 0;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &q.hdr.hdr, &hold);
	if (err || (hold.depth != 16) || hold.sq_held || hold.cq_held || hold.sq_iova ||
	    hold.cq_iova) {
		printf("# FAILED: queues in the heap; err(%d)\n", err);
		goto out;
	}

	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if (err || (hold.sq_held != map) || (hold.cq_held != map) ||
	    (hold.sq_iova != 0x10000000ULL + 8192) || (hold.cq_iova != 0x10000000ULL + 4096) ||
	    (held_count(map) != 2)) {
		printf("# FAILED: placed queues; err(%d) held(%" PRIu64 ")\n", err,
		       held_count(map));
		goto out;
	}
	nvme_server_qpair_unhold(&hold);
	if (held_count(map) || hold.sq_held || hold.cq_held) {
		printf("# FAILED: unhold left held(%" PRIu64 ")\n", held_count(map));
		goto out;
	}

	// The SQ in a region of its own, and the CQ in the heap
	other = upcie_server_map_add(f.a, UPCIE_IPC_MAP_KIND_HOST_FD, 0x20000000ULL, 1 << 20);
	if (!other) {
		goto out;
	}
	at.sq.region = upcie_server_region_set(f.a, other, UPCIE_IPC_DMA_MAP_FLAG_READ);
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if (err || (hold.sq_held != other) || (hold.cq_held != map) ||
	    (hold.sq_iova != 0x20000000ULL + 8192) || (held_count(map) != 1) ||
	    (held_count(other) != 1)) {
		printf("# FAILED: an SQ in a region of its own; err(%d)\n", err);
		goto out;
	}
	nvme_server_qpair_unhold(&hold);
	at.cq.region = NVME_IPC_QUEUE_IN_HEAP;
	at.cq.offset = 0;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if (err || (hold.sq_held != other) || hold.cq_held || hold.cq_iova) {
		printf("# FAILED: a CQ in the heap beside a placed SQ; err(%d)\n", err);
		goto out;
	}
	nvme_server_qpair_unhold(&hold);
	at.cq.region = at.sq.region;
	at.cq.offset = 4096;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if ((err != -EACCES) || held_count(map) || held_count(other)) {
		printf("# FAILED: a CQ in a region the device may not write; err(%d)\n", err);
		goto out;
	}
	at.sq.region = mapped;
	at.cq.region = mapped;

	at.sq.offset = 1 << 20;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if ((err != -EFAULT) || held_count(map) || hold.cq_held) {
		printf("# FAILED: an SQ past its region; err(%d) held(%" PRIu64 ")\n", err,
		       held_count(map));
		goto out;
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

/**
 * Plant a queue pair at qid as though the client had allocated it
 */
static struct nvme_server_qpair *
plant(struct fixture *f, struct upcie_server_conn *conn, uint16_t qid)
{
	struct nvme_server_qpair *e = &f->ns.ctrlrs[0].qpairs[qid];

	memset(e, 0, sizeof(*e));
	e->conn = conn;
	e->qp.qid = qid;
	e->qp.depth = 64;
	nvme_qid_alloc(f->ctrlr.qids, qid);

	return e;
}

static int
status_nqpairs(struct fixture *f)
{
	uint8_t buf[64] = {0};
	struct nvme_ipc_status *st = (void *)buf;
	struct nvme_ipc_status_ctrlr *c = (void *)(st + 1);
	int n = nvme_server_status(&f->ns, buf, f->srv.domain.status_nbytes);

	if ((n != (int)f->srv.domain.status_nbytes) || (st->nctrlrs != 1) ||
	    (st->ctrlr_nbytes != sizeof(*c)) || (c->nsqa != 8)) {
		return -1;
	}
	return (int)c->nqpairs;
}

/**
 * A reset drops every queue pair, keeps the qids the clients hold until they
 * free them or go, forgets those whose client went, and tells each client of
 * the controller
 */
static int
test_a_reset_tells_the_clients(void)
{
	static struct fixture f;
	struct nvme_ipc_ctrlr_reset notice;
	struct nvme_ipc_qpair_free fr;
	struct nvme_server_qpair *held, *orphan;
	ssize_t got;
	int ret = -1, err;

	if (fixture_init(&f)) {
		return -1;
	}
	if (nvme_server_reset(&f.ns, 0) != -ENOSYS) {
		printf("# FAILED: a reset without ctrlr_reset\n");
		goto out;
	}
	f.ns.ctrlr_reset = fake_reset;
	g_resets = 0;
	g_reset_err = -EIO;
	if ((nvme_server_reset(&f.ns, 0) != -EIO) || (f.ns.ctrlrs[0].generation != 0)) {
		printf("# FAILED: a failed reset\n");
		goto out;
	}
	g_reset_err = 0;

	held = plant(&f, f.a, 3);
	orphan = plant(&f, NULL, 5);
	orphan->stuck = 1;
	if ((status_nqpairs(&f) != 1) || (nvme_server_stop(&f.ns, f.a, 0) != 0)) {
		printf("# FAILED: before the reset\n");
		goto out;
	}
	held->stuck = 1;
	if (nvme_server_stop(&f.ns, f.a, 0) != -EIO) {
		printf("# FAILED: stop with a stuck queue pair\n");
		goto out;
	}
	held->stuck = 0;

	err = nvme_server_reset(&f.ns, 0);
	if (err || (g_resets != 2) || (f.ns.ctrlrs[0].generation != 1) || !held->lost ||
	    (held->conn != f.a) || !nvme_qid_is_allocated(f.ctrlr.qids, 3) || orphan->stuck ||
	    nvme_qid_is_allocated(f.ctrlr.qids, 5)) {
		printf("# FAILED: reset; err(%d) lost(%d) orphan(%d)\n", err, held->lost,
		       orphan->stuck);
		goto out;
	}

	memset(&notice, 0, sizeof(notice));
	got = recv(f.sv_a[1], &notice, sizeof(notice), MSG_DONTWAIT);
	if ((got != (ssize_t)sizeof(notice)) || (notice.hdr.hdr.op != UPCIE_IPC_OP_DOMAIN) ||
	    !(notice.hdr.hdr.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) ||
	    (notice.hdr.op != NVME_IPC_OP_CTRLR_RESET) || (notice.generation != 1) ||
	    (notice.hdr.hdr.dev_index != 0)) {
		printf("# FAILED: the notice; got(%zd) op(%u) generation(%u)\n", got,
		       notice.hdr.op, notice.generation);
		goto out;
	}
	if (recv(f.sv_b[1], &notice, sizeof(notice), MSG_DONTWAIT) >= 0) {
		printf("# FAILED: a client not attached was told\n");
		goto out;
	}
	if ((status_nqpairs(&f) != 1) || nvme_server_stop(&f.ns, f.a, 0)) {
		printf("# FAILED: after the reset\n");
		goto out;
	}

	// Only the client that held it frees a lost queue pair, without a delete
	memset(&fr, 0, sizeof(fr));
	fr.qid = 3;
	f.b->devs = 1;
	err = domain(&f, f.b, &fr, NVME_IPC_OP_QPAIR_FREE, sizeof(fr), 0);
	if (err != -ENOENT) {
		printf("# FAILED: another client freed it; err(%d)\n", err);
		goto out;
	}
	err = domain(&f, f.a, &fr, NVME_IPC_OP_QPAIR_FREE, sizeof(fr), 0);
	if ((err != (int)sizeof(fr.hdr)) || held->conn || nvme_qid_is_allocated(f.ctrlr.qids, 3)) {
		printf("# FAILED: free of a lost queue pair; err(%d)\n", err);
		goto out;
	}

	// The release of a client frees its lost queue pairs too
	held = plant(&f, f.a, 4);
	held->lost = 1;
	if (nvme_server_release(&f.ns, f.a) || held->conn ||
	    nvme_qid_is_allocated(f.ctrlr.qids, 4) || status_nqpairs(&f)) {
		printf("# FAILED: release of a lost queue pair\n");
		goto out;
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

/**
 * Each controller's device is added to the server at its device index, so a
 * server with a device of its own takes no controller
 */
static int
test_a_controller_is_its_device(void)
{
	struct fixture f;
	struct nvme_controller other;
	int ret = -1;

	if (fixture_init(&f)) {
		fixture_term(&f);
		return -1;
	}
	if ((f.srv.ndevs != 1) || (f.srv.devs[0].device != &f.ctrlr.dev)) {
		printf("# FAILED: the controller's device is not device 0\n");
		goto out;
	}
	memset(&other, 0, sizeof(other));
	upcie_device_init(&other.dev);
	other.dev.backend = UPCIE_IPC_BACKEND_UIO;
	f.srv.ndevs = 2;
	if ((nvme_server_ctrlr_add(&f.ns, &other) != -EINVAL) || (f.ns.nctrlrs != 1)) {
		printf("# FAILED: a controller after a device of the server's own\n");
		goto out;
	}
	f.srv.ndevs = 1;
	if ((nvme_server_ctrlr_add(&f.ns, &other) != 1) || (f.srv.devs[1].device != &other.dev)) {
		printf("# FAILED: a second controller\n");
		goto out;
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

/**
 * The domain exports BAR0 from SQ0TDBL to the end of the page that holds the
 * last doorbell, and nothing else; the fixture's controller, open through
 * uio, then fails the export with EOPNOTSUPP
 */
static int
test_the_doorbells_are_exported(void)
{
	struct fixture f;
	struct upcie_ipc_region_export ex;
	struct {
		uint32_t index;
		uint64_t offset;
		uint64_t nbytes;
		uint32_t dstrd;
		int expected;
	} cases[] = {
		{VFIO_PCI_BAR0_REGION_INDEX, 0x1000, 0x1000, 0, -EOPNOTSUPP},
		{VFIO_PCI_BAR0_REGION_INDEX, 0x1000, 0x2000, 0, -EACCES},
		{VFIO_PCI_BAR0_REGION_INDEX, 0x0, 0x1000, 0, -EACCES},
		{VFIO_PCI_BAR0_REGION_INDEX, 0x2000, 0x1000, 0, -EACCES},
		{VFIO_PCI_BAR1_REGION_INDEX, 0x1000, 0x1000, 0, -EACCES},
		// A stride of 2^(2+8) bytes puts the CQ 8 doorbell at 0x5400
		{VFIO_PCI_BAR0_REGION_INDEX, 0x1000, 0x5000, 8, -EOPNOTSUPP},
		{VFIO_PCI_BAR0_REGION_INDEX, 0x1000, 0x6000, 8, -EACCES},
	};
	int ret = -1;

	if (fixture_init(&f)) {
		return -1;
	}
	if (f.srv.domain.region_export != nvme_server_region_export) {
		printf("# FAILED: the domain sets no region_export\n");
		goto out;
	}
	f.a->fds_max = UPCIE_IPC_FDS_MAX;
	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		int reply_fds[UPCIE_IPC_FDS_MAX];
		uint32_t reply_nfds = 0;
		int n;

		memset(&ex, 0, sizeof(ex));
		ex.hdr.op = UPCIE_IPC_OP_DEVICE_REGION_EXPORT;
		ex.hdr.nbytes = sizeof(ex);
		ex.hdr.flags = UPCIE_IPC_HDR_TYPE_COMMAND;
		ex.index = cases[i].index;
		ex.offset = cases[i].offset;
		ex.nbytes = cases[i].nbytes;
		f.ctrlr.base.cap = (uint64_t)cases[i].dstrd << 32;
		n = upcie_server_dispatch(&f.srv, f.a, &ex.hdr, NULL, 0, reply_fds, &reply_nfds);
		if ((n != cases[i].expected) || reply_nfds) {
			printf("# FAILED: case %zu; n(%d) expected(%d)\n", i, n,
			       cases[i].expected);
			goto out;
		}
	}
	ret = 0;
out:
	fixture_term(&f);
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"commands_are_checked", test_commands_are_checked},
		{"a_reset_tells_the_clients", test_a_reset_tells_the_clients},
		{"a_controller_is_its_device", test_a_controller_is_its_device},
		{"a_placed_queue_starts_on_a_page", test_a_placed_queue_starts_on_a_page},
		{"a_hold_is_checked_and_let_go", test_a_hold_is_checked_and_let_go},
		{"the_doorbells_are_exported", test_the_doorbells_are_exported},
	};
	int failed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(tests[0]));
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
		int err = tests[i].fn();

		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		failed += err ? 1 : 0;
	}

	return failed ? 1 : 0;
}
