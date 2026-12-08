// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Checks of the NVMe domain of nvme_ipc_msg.h, on the server base of upcie_server.h
 *
 * A server of the NVMe domain answers its commands in a domain of its own, as HOMI does in
 * lib/backend/upcie/xnvme_be_upcie_ipc_serve.c, and uses these for what does not depend on how
 * it runs them: the queue pair entries a controller needs, and the check of a QPAIR_ALLOC with
 * the regions its placed queues lie in, under the base's lock, before the server passes the
 * command to a thread of its own.
 *
 * @file nvme_server.h
 */

#ifndef __UPCIE_NVME_SERVER_H
#define __UPCIE_NVME_SERVER_H

/**
 * What the checks need of the server
 */
struct nvme_server {
	struct upcie_server *srv;
};

/**
 * The qpair entries a controller needs, one past the most qids it allocated
 */
static inline uint32_t
nvme_server_nqpairs(const struct nvme_controller *ctrlr)
{
	uint32_t n = (ctrlr->base.nsqa < ctrlr->base.ncqa) ? ctrlr->base.nsqa : ctrlr->base.ncqa;

	return n + 1;
}

/**
 * Resolve a run of a described region to one address the controller reaches
 *
 * hostmem_shared_desc_addr() refuses a run that leaves its granule. A queue may span granules of
 * a LUT description where they are adjacent in physical memory, as in a hugepage-backed
 * udmabuf mapped without an IOMMU; scattered granules are refused with -ERANGE.
 */
static inline int
nvme_server_desc_run(const struct hostmem_shared_desc *desc, uint64_t offset, uint64_t nbytes,
		     uint64_t *addr)
{
	uint64_t gran, at, next;
	int err;

	if (!desc || (HOSTMEM_SHARED_LUT != desc->kind)) {
		return hostmem_shared_desc_addr(desc, offset, nbytes, addr);
	}
	if (!addr || !nbytes || (desc->gran_shift >= 64)) {
		return -EINVAL;
	}
	if ((offset > desc->nbytes) || (nbytes > (desc->nbytes - offset))) {
		return -ERANGE;
	}

	err = hostmem_shared_desc_addr(desc, offset, 1, addr);
	if (err) {
		return err;
	}
	gran = (uint64_t)1 << desc->gran_shift;
	for (at = (offset | (gran - 1)) + 1; at < offset + nbytes; at += gran) {
		err = hostmem_shared_desc_addr(desc, at, 1, &next);
		if (err) {
			return err;
		}
		if (next != *addr + (at - offset)) {
			return -ERANGE;
		}
	}

	return 0;
}

/**
 * Hold the region a placed queue lies in, at an address the controller reaches
 */
static inline int
nvme_server_queue_hold(struct nvme_server *ns, struct upcie_server_conn *conn, uint32_t dev_index,
		       uint64_t region, uint64_t offset, uint64_t nbytes, uint32_t access,
		       uint64_t *iova, struct upcie_server_map **held)
{
	const struct upcie_ipc_ring_buf buf = {
		.region = region, .offset = offset, .nbytes = nbytes};
	struct upcie_server_map *map;
	int err;

	err = upcie_server_region_get(conn, &buf, access, iova, &map);
	if (err) {
		return err;
	}
	if (ns->srv->aspace_flags[map->status.aspace] & UPCIE_SERVER_ASPACE_UNTRANSLATED) {
		upcie_server_region_put(map);
		return -EOPNOTSUPP;
	}
	// A described mapping holds the queue only where the queue is physically contiguous
	if ((map->desc_offset != UPCIE_IPC_DMA_MAP_NO_DESC) &&
	    nvme_server_desc_run(
		    (const void *)((char *)ns->srv->heap->dmem->base_va + map->desc_offset),
		    offset, nbytes, iova)) {
		upcie_server_region_put(map);
		return -EOPNOTSUPP;
	}
	if ((map->status.kind != UPCIE_IPC_MAP_KIND_HEAP) &&
	    (map->status.aspace != conn->aspaces[dev_index])) {
		upcie_server_region_put(map);
		return -EINVAL;
	}
	// A queue starts on a memory page of the controller's, 4 KiB as CC.MPS=0
	if (*iova & (4096 - 1)) {
		upcie_server_region_put(map);
		return -EINVAL;
	}
	*held = map;

	return 0;
}

/**
 * The queues of a QPAIR_ALLOC, between nvme_server_qpair_hold() and the queue
 * pair's creation
 */
struct nvme_server_qpair_hold {
	uint16_t depth;
	uint64_t sq_iova;                 ///< 0 for an SQ in the heap
	uint64_t cq_iova;                 ///< 0 for a CQ in the heap
	struct upcie_server_map *sq_held; ///< The region under a placed SQ, or NULL
	struct upcie_server_map *cq_held; ///< The region under a placed CQ, or NULL
};

/**
 * Let go of the regions of a hold whose queue pair was not created
 *
 * Needs no lock, so the thread that failed to create the queue pair calls it.
 */
static inline void
nvme_server_qpair_unhold(struct nvme_server_qpair_hold *hold)
{
	if (hold->sq_held) {
		upcie_server_region_put(hold->sq_held);
	}
	if (hold->cq_held) {
		upcie_server_region_put(hold->cq_held);
	}
	hold->sq_held = NULL;
	hold->cq_held = NULL;
}

/**
 * Check a QPAIR_ALLOC, and hold the regions its placed queues lie in
 *
 * Called under the base's lock, as from handle(). A domain that creates queue
 * pairs on a thread of its own passes the hold to that thread, which creates
 * the queue pair at sq_iova and cq_iova and keeps the held regions with it, or
 * calls nvme_server_qpair_unhold().
 *
 * @return 0 with the regions held; -EINVAL for a short command, flags not
 *         zero, a depth below 2, a queue in the heap at an offset, or a placed
 *         queue in another address space or off a 4 KiB page; -EOPNOTSUPP for
 *         a placed queue the controller does not reach at one address; an
 *         errno of upcie_server_region_get(); on error nothing is held
 */
static inline int
nvme_server_qpair_hold(struct nvme_server *ns, struct upcie_server_conn *conn, uint32_t dev_index,
		       const struct upcie_ipc_hdr *msg, struct nvme_server_qpair_hold *hold)
{
	const struct nvme_ipc_qpair_alloc *q = (const void *)msg;
	int err;

	memset(hold, 0, sizeof(*hold));
	if ((msg->nbytes < sizeof(*q)) || q->flags || (q->depth < 2) ||
	    ((q->sq.region == NVME_IPC_QUEUE_IN_HEAP) && q->sq.offset) ||
	    ((q->cq.region == NVME_IPC_QUEUE_IN_HEAP) && q->cq.offset)) {
		return -EINVAL;
	}
	hold->depth = q->depth;
	if (q->cq.region != NVME_IPC_QUEUE_IN_HEAP) {
		err = nvme_server_queue_hold(
			ns, conn, dev_index, q->cq.region, q->cq.offset,
			(uint64_t)hold->depth * sizeof(struct nvme_completion),
			UPCIE_IPC_DMA_MAP_FLAG_WRITE, &hold->cq_iova, &hold->cq_held);
		if (err) {
			return err;
		}
	}
	if (q->sq.region != NVME_IPC_QUEUE_IN_HEAP) {
		err = nvme_server_queue_hold(ns, conn, dev_index, q->sq.region, q->sq.offset,
					     (uint64_t)hold->depth * sizeof(struct nvme_command),
					     UPCIE_IPC_DMA_MAP_FLAG_READ, &hold->sq_iova,
					     &hold->sq_held);
		if (err) {
			nvme_server_qpair_unhold(hold);
			return err;
		}
	}

	return 0;
}

#endif /* __UPCIE_NVME_SERVER_H */
