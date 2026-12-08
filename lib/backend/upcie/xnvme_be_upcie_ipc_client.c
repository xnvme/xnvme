// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The client of a server of the uPCIe device server protocol: attaches the controllers, maps
 * the heap and BAR0, and asks the server for queues, heap memory and admin commands in the
 * domain of nvme_ipc_msg.h.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_ipc_serve.h>

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

/*
 * The process's one connection and the memory it reaches through it. The connection carries
 * one request at a time, and neither registration in the registry nor allocation from the heap
 * is thread-safe, so g_ipc_lock is held around all three; translation through g_ipc.mem.dmem
 * needs no lock.
 */
static struct {
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	int open; ///< Whether conn and mem are set up
} g_ipc;

static pthread_mutex_t g_ipc_lock = PTHREAD_MUTEX_INITIALIZER;

/* Send the command `h` of the NVMe domain about `ctrlr`, and take the reply in it */
static int
_nvme_request(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_ipc_hdr *h, uint32_t op,
	      uint32_t nbytes)
{
	int err;

	h->hdr.op = UPCIE_IPC_OP_DOMAIN;
	h->hdr.nbytes = nbytes;
	h->hdr.dev_index = (uint32_t)ctrlr->index;
	h->op = op;

	pthread_mutex_lock(&g_ipc_lock);
	err = g_ipc.open
		      ? upcie_ipc_conn_request(&g_ipc.conn, &h->hdr, nbytes, NULL, 0, NULL, NULL)
		      : -ENOTCONN;
	pthread_mutex_unlock(&g_ipc_lock);

	if (!err && (h->hdr.nbytes != nbytes)) {
		XNVME_DEBUG("FAILED: op(%u) reply of nbytes(%u)", op, h->hdr.nbytes);
		return -EPROTO;
	}

	return err;
}

/* The in-process server releases what the connection held as it closes */
static void
_conn_close(void)
{
	if (g_upcie_rte.self_served) {
		xnvme_be_upcie_ipc_serve_disconnect_local(&g_ipc.conn);
	} else {
		upcie_ipc_conn_close(&g_ipc.conn);
	}
}

/* A listener's full backlog makes connect() return EAGAIN; it is tried again for this long */
#define IPC_CONNECT_TIMEOUT_MS 1000
#define IPC_CONNECT_RETRY_MS 10

int
xnvme_be_upcie_ipc_client_conn_open(struct upcie_ipc_conn *conn, const char *path, uint32_t flags)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	struct ucred cred = {0};
	socklen_t cred_nbytes = sizeof(cred);
	int sock, err;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		return -ENAMETOOLONG;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	/* Non-blocking, as a listener that never accepts, bound at the path by another user, would
	 * hold a blocking connect once its backlog is full */
	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) {
		return -errno;
	}
	for (int waited_ms = 0;; waited_ms += IPC_CONNECT_RETRY_MS) {
		if (!connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
			break;
		}
		err = -errno;
		if ((err != -EAGAIN) || (waited_ms >= IPC_CONNECT_TIMEOUT_MS)) {
			close(sock);
			return err;
		}
		usleep(IPC_CONNECT_RETRY_MS * 1000);
	}
	if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &cred_nbytes) ||
	    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL) & ~O_NONBLOCK)) {
		err = -errno;
		close(sock);
		return err;
	}
	if (cred.uid && (cred.uid != geteuid())) {
		XNVME_DEBUG("FAILED: the server pid(%d) runs as uid(%u)", cred.pid, cred.uid);
		close(sock);
		return -EPERM;
	}

	err = upcie_ipc_conn_open_sock_as(conn, sock, flags);
	if (err) {
		close(sock);
		conn->sock = -1;
	}

	return err;
}

/* Open the connection and the memory on it; callers hold g_ipc_lock */
static int
_open(uint32_t homi_id)
{
	char path[256] = {0};
	int err;

	if (g_ipc.open) {
		return 0;
	}

	if (g_upcie_rte.self_served) {
		err = xnvme_be_upcie_ipc_serve_connect_local(&g_ipc.conn);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_be_upcie_ipc_serve_connect_local(); err(%d)",
				    err);
			return err;
		}
	} else {
		xnvme_be_upcie_ipc_serve_path(homi_id, path, sizeof(path));
		err = xnvme_be_upcie_ipc_client_conn_open(&g_ipc.conn, path, 0);
	}
	if (err) {
		XNVME_DEBUG("INFO: upcie_ipc_conn_open(%s); err(%d)", path, err);
		return ((err == -ENOENT) || (err == -ECONNREFUSED)) ? -ENOENT : err;
	}
	if (strcmp(g_ipc.conn.domain_name, NVME_IPC_DOMAIN_NAME " 1")) {
		XNVME_DEBUG("FAILED: the server serves domain(%s)", g_ipc.conn.domain_name);
		_conn_close();
		return -EPROTONOSUPPORT;
	}

	err = upcie_ipc_mem_init(&g_ipc.mem, &g_ipc.conn, 4096, xnvme_be_upcie_va_bits());
	if (err) {
		XNVME_DEBUG("FAILED: upcie_ipc_mem_init(); err(%d)", err);
		_conn_close();
		return err;
	}
	g_ipc.open = 1;

	return 0;
}

/* Close what _open() opened; callers hold g_ipc_lock */
static void
_close(void)
{
	if (!g_ipc.open) {
		return;
	}
	upcie_ipc_mem_term(&g_ipc.mem);
	_conn_close();
	memset(&g_ipc, 0, sizeof(g_ipc));
}

/* The server's index of `bdf`, from the devices of its status, with its name of it in `name` */
static int
_index_of(const char *bdf, char *name, size_t name_nbytes)
{
	struct upcie_ipc_status *status = NULL;
	size_t status_nbytes = 0;
	void *buf;
	int err;

	buf = calloc(1, g_ipc.conn.msg_nbytes_max);
	if (!buf) {
		return -ENOMEM;
	}
	err = upcie_ipc_conn_status(&g_ipc.conn, buf, g_ipc.conn.msg_nbytes_max, &status,
				    &status_nbytes);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_ipc_conn_status(); err(%d)", err);
		free(buf);
		return err;
	}

	err = -ENODEV;
	for (uint32_t i = 0; i < status->ndevs; ++i) {
		struct upcie_ipc_status_dev dev;

		upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_DEV, i, &dev,
					    sizeof(dev));
		if (!strncmp(dev.bdf, bdf, sizeof(dev.bdf))) {
			snprintf(name, name_nbytes, "%.*s", (int)sizeof(dev.bdf), dev.bdf);
			err = (int)i;
			break;
		}
	}
	free(buf);

	return err;
}

/* Map BAR0 of the device `index` from the descriptor of its region */
static int
_bar0_map(uint32_t index, void **bar0, uint64_t *bar0_nbytes)
{
	uint8_t buf[256] = {0};
	struct vfio_region_info *info = (void *)buf;
	void *bar;
	int err, fd = -1;

	pthread_mutex_lock(&g_ipc_lock);
	err = upcie_ipc_conn_region_info(&g_ipc.conn, index, VFIO_PCI_BAR0_REGION_INDEX, info,
					 sizeof(buf), &fd);
	pthread_mutex_unlock(&g_ipc_lock);
	if (err || (fd < 0) || !(info->flags & VFIO_REGION_INFO_FLAG_MMAP)) {
		XNVME_DEBUG("FAILED: region info of BAR0; err(%d) fd(%d) flags(0x%x)", err, fd,
			    info->flags);
		if (fd >= 0) {
			close(fd);
		}
		return err ? err : -EPROTO;
	}

	bar = mmap(NULL, info->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)info->offset);
	close(fd);
	if (bar == MAP_FAILED) {
		err = -errno;
		XNVME_DEBUG("FAILED: mmap(BAR0); err(%d)", err);
		return err;
	}
	*bar0 = bar;
	*bar0_nbytes = info->size;

	return 0;
}

int
xnvme_be_upcie_ipc_client_init_connection(uint32_t homi_id, const char *bdf,
					  struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct nvme_ipc_ctrlr c = {0};
	char name[sizeof(ctrlr->bdf)] = {0};
	void *bar0 = NULL;
	uint64_t bar0_nbytes = 0;
	int index, err;

	if (!bdf) {
		return -EINVAL;
	}

	pthread_mutex_lock(&g_ipc_lock);
	err = _open(homi_id);
	if (err) {
		pthread_mutex_unlock(&g_ipc_lock);
		return err;
	}
	index = _index_of(bdf, name, sizeof(name));
	err = (index < 0) ? index : upcie_ipc_mem_attach(&g_ipc.mem, (uint32_t)index);
	if (err) {
		XNVME_DEBUG("FAILED: attaching bdf(%s); err(%d)", bdf, err);
		if (!g_upcie_rte.connection.alive) {
			_close();
		}
		pthread_mutex_unlock(&g_ipc_lock);
		return err;
	}
	if (!g_upcie_rte.connection.alive) {
		g_upcie_rte.mem.dmem = &g_ipc.mem.dmem;
		g_upcie_rte.mem.dmem_alive = 1;
		g_upcie_rte.connection.heap_base = g_ipc.mem.heap;
		g_upcie_rte.connection.heap_nbytes = g_ipc.mem.attach.heap_nbytes;
		g_upcie_rte.connection.alive = 1;
	}
	pthread_mutex_unlock(&g_ipc_lock);

	if (!ctrlr) {
		return 0;
	}
	ctrlr->index = index;

	err = _bar0_map((uint32_t)index, &bar0, &bar0_nbytes);
	if (err) {
		return err;
	}
	err = _nvme_request(ctrlr, &c.hdr, NVME_IPC_OP_CTRLR, sizeof(c));
	if (err) {
		XNVME_DEBUG("FAILED: NVME_IPC_OP_CTRLR; err(%d)", err);
		munmap(bar0, bar0_nbytes);
		return err;
	}
	if (c.base.cap != nvme_mmio_cap_read(bar0)) {
		XNVME_DEBUG("FAILED: the server's CAP is not what this BAR0 reads");
		munmap(bar0, bar0_nbytes);
		return -EPROTO;
	}

	ctrlr->bar0 = bar0;
	ctrlr->bar0_nbytes = bar0_nbytes;
	ctrlr->base = c.base;
	snprintf(ctrlr->bdf, sizeof(ctrlr->bdf), "%s", name);
	ctrlr->attached = 1;

	return 0;
}

int
xnvme_be_upcie_ipc_client_detach(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	int err;

	pthread_mutex_lock(&g_ipc_lock);
	err = g_ipc.open ? upcie_ipc_mem_detach(&g_ipc.mem, (uint32_t)ctrlr->index) : -ENOTCONN;
	pthread_mutex_unlock(&g_ipc_lock);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_ipc_mem_detach(%d); err(%d)", ctrlr->index, err);
	}
	ctrlr->attached = 0;

	return err;
}

int
xnvme_be_upcie_ipc_client_admin(struct xnvme_be_upcie_ctrlr *ctrlr, const struct nvme_command *cmd,
				struct nvme_completion *cpl)
{
	struct nvme_ipc_admin_cmd a = {0};
	int err;

	memcpy(&a.cmd, cmd, sizeof(a.cmd));
	err = _nvme_request(ctrlr, &a.hdr, NVME_IPC_OP_ADMIN_CMD, sizeof(a));
	if (err) {
		return err;
	}
	memcpy(cpl, &a.cpl, sizeof(*cpl));

	return 0;
}

/* Name `[va, va + nbytes)` by region handle and offset; callers hold g_ipc_lock */
static int
_place(const void *va, size_t nbytes, struct nvme_ipc_queue_place *place)
{
	struct upcie_ipc_ring_buf buf = {0};
	int err;

	err = upcie_ipc_mem_region(&g_ipc.mem, va, nbytes, &buf);
	if (err) {
		XNVME_DEBUG("FAILED: no region handle covers va(%p) nbytes(%zu)", va, nbytes);
		/* Registered without a region handle: the heap's own registration */
		return dmamem_registry_backing_find(&g_ipc.mem.dmem.registry, (uint64_t)va, nbytes)
			       ? -EOPNOTSUPP
			       : -EINVAL;
	}
	place->region = buf.region;
	place->offset = buf.offset;

	return 0;
}

int
xnvme_be_upcie_ipc_client_qpair_alloc(struct xnvme_be_upcie_ctrlr *ctrlr, uint16_t depth,
				      struct nvme_ioqpair *allocation)
{
	return xnvme_be_upcie_ipc_client_qpair_alloc_at(ctrlr, depth, NULL, NULL, allocation);
}

int
xnvme_be_upcie_ipc_client_qpair_alloc_at(struct xnvme_be_upcie_ctrlr *ctrlr, uint16_t depth,
					 const void *sq, const void *cq,
					 struct nvme_ioqpair *allocation)
{
	struct nvme_ipc_qpair_alloc q = {
		.sq = {.region = NVME_IPC_QUEUE_IN_HEAP},
		.cq = {.region = NVME_IPC_QUEUE_IN_HEAP},
		.depth = depth,
	};
	int err = 0;

	if (sq || cq) {
		pthread_mutex_lock(&g_ipc_lock);
		if (!g_ipc.open) {
			err = -ENOTCONN;
		}
		if (!err && sq) {
			err = _place(sq, (size_t)depth * sizeof(struct nvme_command), &q.sq);
		}
		if (!err && cq) {
			err = _place(cq, (size_t)depth * sizeof(struct nvme_completion), &q.cq);
		}
		pthread_mutex_unlock(&g_ipc_lock);
		if (err) {
			return err;
		}
	}

	err = _nvme_request(ctrlr, &q.hdr, NVME_IPC_OP_QPAIR_ALLOC, sizeof(q));
	if (err) {
		return err;
	}
	*allocation = q.qpair;

	return 0;
}

int
xnvme_be_upcie_ipc_client_qpair_free(struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid)
{
	struct nvme_ipc_qpair_free f = {.qid = qid};

	return _nvme_request(ctrlr, &f.hdr, NVME_IPC_OP_QPAIR_FREE, sizeof(f));
}

void *
xnvme_be_upcie_ipc_client_heap_alloc(size_t nbytes)
{
	void *buf;

	pthread_mutex_lock(&g_ipc_lock);
	if (!g_ipc.open) {
		pthread_mutex_unlock(&g_ipc_lock);
		errno = ENOTCONN;
		return NULL;
	}
	/* Page-aligned, as an owner's heap allocations are, for queues and PRPs */
	buf = upcie_ipc_mem_heap_alloc(&g_ipc.mem, nbytes, 4096);
	pthread_mutex_unlock(&g_ipc_lock);

	return buf;
}

int
xnvme_be_upcie_ipc_client_heap_free(void *buf)
{
	int err;

	pthread_mutex_lock(&g_ipc_lock);
	if (!g_ipc.open) {
		pthread_mutex_unlock(&g_ipc_lock);
		return -ENOTCONN;
	}
	err = upcie_ipc_mem_heap_free(&g_ipc.mem, buf);
	pthread_mutex_unlock(&g_ipc_lock);

	return err;
}

int
xnvme_be_upcie_ipc_client_doorbells_export(struct xnvme_be_upcie_ctrlr *ctrlr, uint64_t offset,
					   uint64_t nbytes, int *fd)
{
	int err;

	pthread_mutex_lock(&g_ipc_lock);
	err = g_ipc.open ? upcie_ipc_conn_region_export(&g_ipc.conn, (uint32_t)ctrlr->index,
							VFIO_PCI_BAR0_REGION_INDEX, offset, nbytes,
							fd)
			 : -ENOTCONN;
	pthread_mutex_unlock(&g_ipc_lock);

	return err;
}

/* Whether the server passed an IOMMU address space this process maps its own memory into */
static int
_maps_own(void)
{
	return (g_ipc.mem.aspace.fd >= 0) &&
	       ((g_ipc.mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) ||
		(g_ipc.mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_TYPE1));
}

/* Whether this process registers its own memory: mapped into the IOMMU, or without one by the
 * physical addresses of its pages, which upcie_ipc_mem_register() reads from pagemap */
static int
_reports_own(void)
{
	return _maps_own() || (g_ipc.mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_NONE);
}

int
xnvme_be_upcie_ipc_client_register(void *vaddr, size_t nbytes, int fd)
{
	uint32_t flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	int err;

	pthread_mutex_lock(&g_ipc_lock);
	if (!g_ipc.open) {
		err = -ENOTCONN;
	} else if ((fd < 0) && !_reports_own()) {
		err = -EOPNOTSUPP;
	} else if ((fd < 0) && (g_ipc.mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_NONE) &&
		   madvise(vaddr, nbytes, MADV_POPULATE_WRITE) && (errno != EINVAL)) {
		// pagemap gives no frame for a page never touched, and the shared zero page for
		// anonymous memory read but never written; a write fault gives each page its own frame.
		// A kernel before 5.14 returns EINVAL for MADV_POPULATE_WRITE; the pages are then read
		// as they are.
		err = -errno;
		XNVME_DEBUG("FAILED: populating vaddr(%p) nbytes(%zu); err(%d)", vaddr, nbytes, err);
	} else if ((fd < 0) && _maps_own() &&
		   (g_ipc.mem.attach.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) &&
		   xnvme_be_upcie_iova_window_clear((uint64_t)vaddr, nbytes)) {
		err = -ERANGE;
	} else {
		err = upcie_ipc_mem_register(
			&g_ipc.mem, vaddr, nbytes, fd, 0,
			flags | ((fd >= 0) ? UPCIE_IPC_DMA_MAP_FLAG_DMABUF : 0));
	}
	pthread_mutex_unlock(&g_ipc_lock);

	return err;
}

int
xnvme_be_upcie_ipc_client_unregister(void *vaddr)
{
	int err;

	pthread_mutex_lock(&g_ipc_lock);
	err = g_ipc.open ? upcie_ipc_mem_unregister(&g_ipc.mem, vaddr) : -ENOTCONN;
	pthread_mutex_unlock(&g_ipc_lock);

	return err;
}

int
xnvme_be_upcie_ipc_client_alignment(size_t *align)
{
	uint64_t pgsizes;

	pthread_mutex_lock(&g_ipc_lock);
	if (!g_ipc.open || !_reports_own()) {
		pthread_mutex_unlock(&g_ipc_lock);
		return -ENOSYS;
	}
	if (!_maps_own()) {
		/* Pagemap is read at the registry's granule, which must be physically contiguous
		 */
		*align = (size_t)g_ipc.mem.dmem.registry.gran_mask + 1;
		pthread_mutex_unlock(&g_ipc_lock);
		return 0;
	}
	pgsizes = g_ipc.conn.pgsizes;
	pthread_mutex_unlock(&g_ipc_lock);

	*align = (size_t)sysconf(_SC_PAGESIZE);
	if ((pgsizes & (~pgsizes + 1)) > *align) {
		*align = (size_t)(pgsizes & (~pgsizes + 1));
	}

	return 0;
}

int
xnvme_be_upcie_ipc_client_server_gone(void)
{
	int err;

	/* A thread in a request reads the socket; the server answered it, or it finds out */
	if (pthread_mutex_trylock(&g_ipc_lock)) {
		return 0;
	}
	err = g_ipc.open ? upcie_ipc_conn_alive(&g_ipc.conn) : -ENOTCONN;
	pthread_mutex_unlock(&g_ipc_lock);

	return err != 0;
}

void
xnvme_be_upcie_ipc_client_disconnect(void)
{
	pthread_mutex_lock(&g_ipc_lock);
	_close();
	pthread_mutex_unlock(&g_ipc_lock);

	g_upcie_rte.mem.dmem = NULL;
	g_upcie_rte.mem.dmem_alive = 0;
}
#endif
