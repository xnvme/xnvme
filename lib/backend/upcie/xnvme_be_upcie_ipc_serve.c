// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The listener of the uPCIe device server protocol, beside nvme_cplane: uPCIe's server base
 * answers version, admission, device information, region information, the heap, mappings and
 * status for the controllers HOMI holds. It runs on the thread that reads nvme_cplane.
 */
#include <errno.h>

#include <libxnvme.h>
#include <libxnvme_cplane.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_serve_mem.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <xnvme_be_state.h>

static struct upcie_server g_upcie_ipc_srv;
static struct upcie_server_aspace_ops g_upcie_ipc_base_ops;
static char g_upcie_ipc_uris[XNVME_CPLANE_MAX_CTRLRS][XNVME_IDENT_URI_LEN];
static int g_upcie_ipc_alive;

/*
 * A mapping's cookie: HOMI's registration of a dma-buf, or the cookie of a mapping the base's
 * own mapper made, which the type1 mapper needs back
 */
struct ipc_map {
	struct xnvme_be_upcie_cplane_registration reg;
	int registered;
	uint64_t base_cookie;
};

void
xnvme_be_upcie_ipc_serve_path(uint32_t homi_id, char *path, size_t nbytes)
{
	snprintf(path, nbytes, "/tmp/xnvme-homi-%u-upcie.sock", homi_id);
}

/*
 * The heap is HOMI's, which nvme_cplane and the controllers' threads allocate from under
 * g_upcie_rte.mem.lock; taken here inside the base's lock, so the base's lock comes first
 */
static int
_heap_alloc(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn), uint64_t nbytes,
	    uint64_t align, uint64_t *offset, uint64_t *alloc_nbytes)
{
	return xnvme_be_upcie_cplane_serve_buf_alloc(nbytes, align, offset, alloc_nbytes);
}

static void
_heap_free(void *XNVME_UNUSED(arg), struct upcie_server_conn *XNVME_UNUSED(conn), uint64_t offset)
{
	xnvme_be_upcie_cplane_serve_buf_free(offset);
}

/*
 * A dma-buf at an IOVA the server chooses, or where no IOMMU translates, is registered as
 * nvme_cplane registers one: into the IOAS, or by the pages' addresses through dmabuf_import,
 * described in the heap. The base's mapper takes the rest: memfds, and dma-bufs at the IOVA the
 * client asks for.
 */
static int
_dma_map(void *XNVME_UNUSED(arg), int fd, const struct upcie_ipc_dma_map *cmd, uint8_t aspace,
	 enum upcie_ipc_iova_policy policy, uint64_t *iova, uint64_t *desc_offset,
	 uint64_t *cookie)
{
	const struct hostmem_shared_desc *desc;
	struct ipc_map *map;
	int err;

	map = calloc(1, sizeof(*map));
	if (!map) {
		return -ENOMEM;
	}

	if (!(cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) ||
	    (policy == UPCIE_IPC_IOVA_POLICY_VA)) {
		if (!g_upcie_ipc_base_ops.dma_map) {
			free(map);
			return -EOPNOTSUPP;
		}
		err = g_upcie_ipc_base_ops.dma_map(g_upcie_ipc_base_ops.arg, fd, cmd, aspace,
						   policy, iova, desc_offset, &map->base_cookie);
		if (err) {
			free(map);
			return err;
		}
		*cookie = (uint64_t)(uintptr_t)map;

		return 0;
	}

	if (cmd->offset || (cmd->hdr.dev_index >= XNVME_CPLANE_MAX_CTRLRS)) {
		free(map);
		return -EINVAL;
	}

	err = xnvme_be_upcie_cplane_serve_register_mem(
		fd, cmd->size, cmd->page_size, g_upcie_ipc_uris[cmd->hdr.dev_index], &map->reg);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_serve_register_mem(); err(%d)", err);
		free(map);
		return err;
	}
	map->registered = 1;

	desc = (const void *)((char *)g_upcie_rte.mem.dmem->base_va + map->reg.desc_offset);
	err = hostmem_shared_desc_addr(desc, 0, 1, iova);
	if (err) {
		XNVME_DEBUG("FAILED: hostmem_shared_desc_addr(); err(%d)", err);
		xnvme_be_upcie_cplane_serve_unregister_mem(&map->reg);
		free(map);
		return err;
	}
	*desc_offset = map->reg.desc_offset;
	*cookie = (uint64_t)(uintptr_t)map;

	return 0;
}

static int
_dma_unmap(void *XNVME_UNUSED(arg), const struct upcie_server_map *map)
{
	struct ipc_map *ours = (void *)(uintptr_t)map->cookie;
	struct upcie_server_map base;
	int err = 0;

	/* A mapping the client made through the passed address space, and reported */
	if (!ours) {
		return g_upcie_ipc_base_ops.dma_unmap
			       ? g_upcie_ipc_base_ops.dma_unmap(g_upcie_ipc_base_ops.arg, map)
			       : 0;
	}

	if (ours->registered) {
		xnvme_be_upcie_cplane_serve_unregister_mem(&ours->reg);
	} else if (g_upcie_ipc_base_ops.dma_unmap) {
		base = *map;
		base.cookie = ours->base_cookie;
		err = g_upcie_ipc_base_ops.dma_unmap(g_upcie_ipc_base_ops.arg, &base);
		if (err) {
			return err;
		}
	}
	free(ours);

	return err;
}

/* The server's own uid is a client, root an observer, and nobody else is admitted */
static enum upcie_server_admit
_admit(void *XNVME_UNUSED(arg), const struct ucred *cred)
{
	if (cred->uid == geteuid()) {
		return UPCIE_SERVER_ADMIT_FULL;
	}

	return cred->uid ? UPCIE_SERVER_ADMIT_REFUSE : UPCIE_SERVER_ADMIT_OBSERVER;
}

int
xnvme_be_upcie_ipc_serve_start(struct xnvme_dev **devs, int ndevs, uint32_t homi_id,
			       uint64_t desc_offset)
{
	struct upcie_server *srv = &g_upcie_ipc_srv;
	char path[sizeof(srv->path)];
	int err;

	if (g_upcie_ipc_alive) {
		return -EBUSY;
	}
	if (!devs || (ndevs < 1) || (ndevs > XNVME_CPLANE_MAX_CTRLRS) ||
	    !g_upcie_rte.aspace_alive || !g_upcie_rte.mem.heap_alive) {
		return -EINVAL;
	}

	err = upcie_server_init(srv);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_init(); err(%d)", err);
		return err;
	}

	srv->heap = &g_upcie_rte.mem.heap;
	srv->heap_desc_offset = desc_offset;
	srv->domain.heap_alloc = _heap_alloc;
	srv->domain.heap_free = _heap_free;
	srv->admit = _admit;

	for (int i = 0; i < ndevs; ++i) {
		struct xnvme_be_upcie_state *state = &xnvme_be_state(devs[i])->upcie_state;

		snprintf(g_upcie_ipc_uris[i], sizeof(g_upcie_ipc_uris[i]), "%s",
			 devs[i]->ident.uri);
		err = upcie_server_dev_add(srv, &state->ctrlr->ctrl->dev);
		if (err != i) {
			XNVME_DEBUG("FAILED: upcie_server_dev_add(%s); err(%d)",
				    devs[i]->ident.uri, err);
			upcie_server_term(srv);
			return (err < 0) ? err : -EIO;
		}
	}

	upcie_server_use_aspace(srv, &g_upcie_rte.aspace, UPCIE_IPC_IOVA_POLICY_VA, 1);
	g_upcie_ipc_base_ops = srv->ops;
	srv->ops.dma_map = _dma_map;
	srv->ops.dma_unmap = _dma_unmap;
	srv->ops.arg = NULL;

	xnvme_be_upcie_ipc_serve_path(homi_id, path, sizeof(path));
	err = upcie_server_listen(srv, path);
	if (err) {
		XNVME_DEBUG("FAILED: upcie_server_listen(%s); err(%d)", path, err);
		upcie_server_term(srv);
		return err;
	}

	g_upcie_ipc_alive = 1;

	return 0;
}

int
xnvme_be_upcie_ipc_serve_pollfds(struct pollfd *pfds, int max)
{
	if (!g_upcie_ipc_alive) {
		return 0;
	}

	return upcie_server_pollfds(&g_upcie_ipc_srv, pfds, max);
}

void
xnvme_be_upcie_ipc_serve_step(int fd, short revents)
{
	if (g_upcie_ipc_alive) {
		upcie_server_step(&g_upcie_ipc_srv, fd, revents);
	}
}

void
xnvme_be_upcie_ipc_serve_stop(void)
{
	if (!g_upcie_ipc_alive) {
		return;
	}

	upcie_server_term(&g_upcie_ipc_srv);
	g_upcie_ipc_alive = 0;
}

#endif /* XNVME_BE_UPCIE_ENABLED */
