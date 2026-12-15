// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The checks of nvme_server.h, where no controller is touched
 *
 * A QPAIR_ALLOC is checked, and the regions of its placed queues are held at the addresses the
 * controller reaches them, then let go, on a server base without a device.
 */
#include <xnvme_be_upcie.h>

struct fixture {
	struct upcie_server srv;
	struct nvme_server ns;
	struct upcie_server_conn *a; ///< The client that maps the regions
	int sv_a[2];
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
	    upcie_server_adopt(&f->srv, f->sv_a[0])) {
		return -1;
	}
	f->ns.srv = &f->srv;
	f->a = conn_of(&f->srv, f->sv_a[0]);
	if (!f->a) {
		return -1;
	}
	// Attach the client to controller 0 in address space 0, as ATTACH does
	f->a->devs |= 1ULL;
	f->a->aspaces[0] = 0;

	return 0;
}

static void
fixture_term(struct fixture *f)
{
	upcie_server_term(&f->srv);
	close(f->sv_a[1]);
}

/**
 * A queue placed off a memory page of the controller's is refused, and its region is not
 * left held
 */
static int
test_a_placed_queue_starts_on_a_page(void)
{
	static struct fixture f;
	struct nvme_server_qpair_hold hold;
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
		at.hdr.hdr.nbytes = sizeof(at);
		err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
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
 * A placed queue in a region that is retired, named by a handle of an earlier generation, named by
 * another client, in another address space than the client's for the controller, or for a
 * controller the client is not attached to, is refused, and nothing is held
 */
static int
test_a_stale_or_foreign_region_is_refused(void)
{
	static struct fixture f;
	struct nvme_server_qpair_hold hold;
	struct nvme_ipc_qpair_alloc at;
	struct upcie_server_conn *b;
	struct upcie_server_map *map;
	uint64_t old;
	int sv_b[2] = {-1, -1};
	int ret = -1, err;

	if (fixture_init(&f)) {
		return -1;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv_b) || upcie_server_adopt(&f.srv, sv_b[0])) {
		goto out;
	}
	b = conn_of(&f.srv, sv_b[0]);
	map = upcie_server_map_add(f.a, UPCIE_IPC_MAP_KIND_HOST_FD, 0x10000000ULL, 1 << 20);
	if (!b || !map) {
		goto out;
	}
	memset(&at, 0, sizeof(at));
	at.hdr.hdr.nbytes = sizeof(at);
	at.depth = 32;
	at.sq.region = NVME_IPC_QUEUE_IN_HEAP;
	at.cq.offset = 4096;

	old = upcie_server_region_set(f.a, map,
				      UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
	at.cq.region = old;
	err = nvme_server_qpair_hold(&f.ns, b, 0, &at.hdr.hdr, &hold);
	if ((err != -ESTALE) || held_count(map)) {
		printf("# FAILED: a region of another client; err(%d)\n", err);
		goto out;
	}
	if (upcie_server_region_retire(map)) {
		goto out;
	}
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if ((err != -ESTALE) || held_count(map)) {
		printf("# FAILED: a retired region; err(%d)\n", err);
		goto out;
	}
	at.cq.region = upcie_server_region_set(
		f.a, map, UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
	at.sq.region = old;
	at.sq.offset = 8192;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if ((err != -ESTALE) || held_count(map)) {
		printf("# FAILED: an SQ named by a handle of an earlier generation; err(%d) "
		       "held(%" PRIu64 ")\n",
		       err, held_count(map));
		goto out;
	}
	at.sq.region = NVME_IPC_QUEUE_IN_HEAP;
	at.sq.offset = 0;

	map->status.aspace = 1;
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if ((err != -EXDEV) || held_count(map)) {
		printf("# FAILED: a region in another address space; err(%d)\n", err);
		goto out;
	}
	map->status.aspace = 0;
	err = nvme_server_qpair_hold(&f.ns, f.a, 1, &at.hdr.hdr, &hold);
	if ((err != -EXDEV) || held_count(map)) {
		printf("# FAILED: a controller the client is not attached to; err(%d)\n", err);
		goto out;
	}
	err = nvme_server_qpair_hold(&f.ns, f.a, 0, &at.hdr.hdr, &hold);
	if (err || (hold.cq_held != map)) {
		printf("# FAILED: the current handle; err(%d)\n", err);
		goto out;
	}
	nvme_server_qpair_unhold(&hold);
	ret = 0;
out:
	fixture_term(&f);
	if (sv_b[1] >= 0) {
		close(sv_b[1]);
	}
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"a_placed_queue_starts_on_a_page", test_a_placed_queue_starts_on_a_page},
		{"a_hold_is_checked_and_let_go", test_a_hold_is_checked_and_let_go},
		{"a_stale_or_foreign_region_is_refused",
		 test_a_stale_or_foreign_region_is_refused},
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
