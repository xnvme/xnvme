// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The control plane of a controller served to other processes
 *
 * A server holding a controller does, on request, what a process using it
 * must not do itself: admin commands, creating and deleting queues, and
 * handing out memory the device can reach. A client keeps the data plane: it
 * submits I/O on its own queues and rings its own doorbells. It never touches
 * the admin queue, whose head and tail the server holds by value, nor
 * allocates from the heap, whose free list has no lock. Admin payloads do not
 * travel: the client names memory the device can reach, and the server puts
 * that address in the command.
 *
 * Requests and replies are fixed-size messages on a SOCK_SEQPACKET unix
 * socket, one message per packet, so a message and the descriptors it carries
 * arrive together or not at all. None of it is on the I/O path.
 *
 * @file nvme_cplane.h
 * @version 0.13.0
 */

#ifndef __UPCIE_NVME_CPLANE_H
#define __UPCIE_NVME_CPLANE_H

/* struct nvme_cplane_msg and what it describes; the value uPCIe gave it, so peers agree */
#define NVME_CPLANE_VERSION 2U

/**
 * What a message asks for, or answers
 *
 * A client sends NVME_CPLANE_OP_INIT_CONNECTION once per controller. The reply
 * carries two descriptors, the heap and then BAR0. The heap comes back every
 * time, and a client that has mapped it already closes the new one. Queue,
 * buffer and memory requests are refused before it, since heap offsets mean
 * nothing unmapped; NVME_CPLANE_OP_STATUS and NVME_CPLANE_OP_ADMIN_CMD are not.
 *
 * A server whose heap sits behind an IOMMU at an IOVA equal to its own
 * address adds a third descriptor, the iommufd or the type1 container, and
 * names which. A client mapping the heap at that same address then has one
 * address space with the server: it maps memory of its own into it at an IOVA
 * equal to its address, and translation stays arithmetic. A range already
 * taken is refused, so two clients cannot claim the same addresses. The memory
 * is the client's, and so is removing its mappings: the server neither hears
 * of them nor removes them. A client removes them as it tears down; one that
 * dies first leaves them until the address space goes.
 *
 * NVME_CPLANE_OP_REGISTER_MEM answers with a heap offset to a description
 * rather than an address, since without an IOMMU the description is a table
 * with an entry per granule.
 *
 * NVME_CPLANE_OP_ALLOC_IOQPAIR_AT places the SQ, the CQ or both in a region
 * the client registered, and the rest in the heap. A GPU issuing I/O itself
 * needs both where it writes and reads the entries; a host doing P2P into
 * device memory wants only the CQ there, beside the data, so the drive's
 * posted writes do not alternate between two destinations. The server
 * allocates the qid and creates the queues. The reply names the heap queues
 * and PRP scratch as NVME_CPLANE_OP_ALLOC_IOQPAIR does; one standing in for a
 * queue placed in the registration is never used by the controller, and a
 * host client mirrors completions into it so nvme_qpair_reap_cpl() works
 * unchanged.
 */
enum nvme_cplane_op {
	NVME_CPLANE_OP_INIT_CONNECTION  = 1,  ///< Client asks for the controller named by index
	NVME_CPLANE_OP_ALLOC_IOQPAIR    = 2,  ///< Client asks for a queue of a given depth
	NVME_CPLANE_OP_FREE_IOQPAIR     = 3,  ///< Client hands a queue back
	NVME_CPLANE_OP_ADMIN_CMD        = 4,  ///< Client asks for an admin command to be submitted
	NVME_CPLANE_OP_ALLOC_BUF        = 5,  ///< Client asks for DMA memory it cannot allocate
	NVME_CPLANE_OP_FREE_BUF         = 6,  ///< Client hands that memory back
	NVME_CPLANE_OP_STATUS           = 7,  ///< Anybody asks what the server is holding
	NVME_CPLANE_OP_REGISTER_MEM     = 8,  ///< Client asks for its dma-buf to be made reachable
	NVME_CPLANE_OP_UNREGISTER_MEM   = 9,  ///< Client hands a registration back
	NVME_CPLANE_OP_ALLOC_IOQPAIR_AT = 10, ///< Client asks for a queue in memory it registered
};

/**
 * Bytes of operation payload in every message, whatever the operation
 */
#define NVME_CPLANE_PAYLOAD_NBYTES 80

/**
 * What the third descriptor of an NVME_CPLANE_OP_INIT_CONNECTION reply is
 */
enum nvme_cplane_iommu {
	NVME_CPLANE_IOMMU_NONE    = 0, ///< There is none
	NVME_CPLANE_IOMMU_IOMMUFD = 1, ///< An iommufd, with the IOAS named
	NVME_CPLANE_IOMMU_TYPE1   = 2, ///< A vfio type1 container
};

/**
 * NVME_CPLANE_OP_INIT_CONNECTION: what a client needs to use the controller
 */
struct nvme_cplane_init_connection {
	struct nvme_controller_base ctrlr; ///< Reply: what the controller was opened with
	uint64_t heap_nbytes;              ///< Reply: what the client should expect to map
	uint64_t desc_offset;              ///< Reply: the heap's hostmem_shared_desc
	uint64_t bar0_nbytes;              ///< Reply: size of the BAR0 mapping to make
	char bdf[16];                      ///< Reply: the controller, for the client to check
	uint32_t ioas_id;                  ///< Reply: the IOAS, with NVME_CPLANE_IOMMU_IOMMUFD
	uint8_t iommu;                     ///< Reply: an enum nvme_cplane_iommu
	uint8_t _rsvd[11];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_init_connection) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_init_connection is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_ALLOC_IOQPAIR: a queue pair in the heap
 */
struct nvme_cplane_alloc_ioqpair {
	struct nvme_ioqpair allocation; ///< Reply: the queue allocated
	uint16_t depth;                 ///< Request: entries wanted
	uint8_t _rsvd[46];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_alloc_ioqpair) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_alloc_ioqpair is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_FREE_IOQPAIR: a queue pair handed back
 */
struct nvme_cplane_free_ioqpair {
	uint32_t qid; ///< Request: the queue being handed back
	uint8_t _rsvd[76];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_free_ioqpair) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_free_ioqpair is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_ADMIN_CMD: an admin command submitted on the client's behalf
 */
struct nvme_cplane_admin_cmd {
	struct nvme_command cmd;    ///< Request: what to submit
	struct nvme_completion cpl; ///< Reply: what came back
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_admin_cmd) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_admin_cmd is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_ALLOC_BUF and NVME_CPLANE_OP_FREE_BUF: heap memory
 */
struct nvme_cplane_buf {
	uint64_t nbytes; ///< Request: how much is wanted
	uint64_t offset; ///< Reply, and the request when freeing
	uint8_t _rsvd[64];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_buf) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_buf is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_STATUS: what the server is holding
 */
struct nvme_cplane_status {
	uint32_t ndevs;          ///< Reply: controllers this server holds
	uint32_t nclients;       ///< Reply: connections over all controllers
	uint32_t nclients_ctrlr; ///< Reply: of those, given this controller's fds
	uint32_t nqueues;        ///< Reply: queues they hold on this controller
	uint32_t nsq_total;      ///< Reply: I/O Submission Queues allocated, 0 if unknown
	uint32_t ncq_total;      ///< Reply: I/O Completion Queues allocated, 0 if unknown
	char bdf[16];            ///< Reply: the controller being served
	uint8_t _rsvd[40];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_status) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_status is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * NVME_CPLANE_OP_REGISTER_MEM and NVME_CPLANE_OP_UNREGISTER_MEM: memory of the client's
 *
 * The request carries the dma-buf naming the region.
 */
struct nvme_cplane_mem {
	uint64_t nbytes;      ///< Request: how much the dma-buf covers
	uint64_t desc_offset; ///< Reply, and the request when unregistering
	uint32_t page_size;   ///< Request: granule, which a dma-buf does not say
	uint8_t _rsvd[60];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_mem) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_mem is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * Where NVME_CPLANE_OP_ALLOC_IOQPAIR_AT leaves a queue to the heap
 */
#define NVME_CPLANE_QUEUE_IN_HEAP UINT64_MAX

/**
 * NVME_CPLANE_OP_ALLOC_IOQPAIR_AT: a queue pair placed in a registration
 */
struct nvme_cplane_alloc_ioqpair_at {
	struct nvme_ioqpair allocation; ///< Reply: the queue allocated, as in the heap
	uint64_t desc_offset;           ///< Request: the registration a placed queue lives in
	uint64_t sq_offset; ///< Request: the SQ in the registration, or NVME_CPLANE_QUEUE_IN_HEAP
	uint64_t cq_offset; ///< Request: the CQ in the registration, or NVME_CPLANE_QUEUE_IN_HEAP
	uint16_t depth;     ///< Request: entries wanted
	uint8_t _rsvd[22];
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_alloc_ioqpair_at) == NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_alloc_ioqpair_at is not NVME_CPLANE_PAYLOAD_NBYTES")

/**
 * One message in either direction, request and reply sharing a layout
 *
 * One socket serves every controller, and a client learns the range of index
 * from NVME_CPLANE_OP_STATUS at index zero.
 */
struct nvme_cplane_msg {
	uint32_t op;      ///< One of enum nvme_cplane_op
	uint32_t version; ///< NVME_CPLANE_VERSION as the sender knows it
	int32_t result;   ///< Replies only: 0, or a negative errno
	uint32_t nfds;    ///< Descriptors accompanying this message
	uint32_t index;   ///< Which of the server's controllers, from zero
	uint32_t _rsvd;

	union {
		struct nvme_cplane_init_connection init_connection;
		struct nvme_cplane_alloc_ioqpair alloc_ioqpair;
		struct nvme_cplane_free_ioqpair free_ioqpair;
		struct nvme_cplane_admin_cmd admin_cmd;
		struct nvme_cplane_buf buf;
		struct nvme_cplane_status status;
		struct nvme_cplane_mem mem;
		struct nvme_cplane_alloc_ioqpair_at alloc_ioqpair_at;
	} u; ///< Per-operation payload, named by op
};

UPCIE_STATIC_ASSERT(sizeof(struct nvme_cplane_msg) == 24 + NVME_CPLANE_PAYLOAD_NBYTES,
		    "nvme_cplane_msg changed size; bump NVME_CPLANE_VERSION")

#define NVME_CPLANE_FDS_MAX 3 ///< Most descriptors one message carries

/**
 * Send one message, optionally with descriptors attached
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The message to send
 * @param fds Descriptors to attach, or NULL
 * @param nfds How many, at most NVME_CPLANE_FDS_MAX
 * @param flags Passed to sendmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -EAGAIN when MSG_DONTWAIT was given and the peer is
 *         not reading, -EPIPE when the peer is gone, negative errno on error
 */
static inline int
nvme_cplane_msg_send_flags(int sock, const struct nvme_cplane_msg *msg, const int *fds,
			   uint32_t nfds, int flags)
{
	char control[CMSG_SPACE(sizeof(int) * NVME_CPLANE_FDS_MAX)] = {0};
	struct iovec iov  = {.iov_base = (void *)msg, .iov_len = sizeof(*msg)};
	struct msghdr hdr = {0};
	ssize_t nbytes;

	if ((sock < 0) || !msg || (nfds > NVME_CPLANE_FDS_MAX) || (nfds && !fds)) {
		return -EINVAL;
	}

	hdr.msg_iov    = &iov;
	hdr.msg_iovlen = 1;

	if (nfds) {
		struct cmsghdr *cmsg;

		hdr.msg_control    = control;
		hdr.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);

		cmsg             = CMSG_FIRSTHDR(&hdr);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type  = SCM_RIGHTS;
		cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * nfds);
		memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * nfds);
	}

	do {
		nbytes = sendmsg(sock, &hdr, MSG_NOSIGNAL | flags);
	} while ((nbytes < 0) && (errno == EINTR));
	if (nbytes < 0) {
		return -errno;
	}
	if (nbytes != (ssize_t)sizeof(*msg)) {
		return -EPROTO;
	}

	return 0;
}

/**
 * Send one message, waiting for room where there is none
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The message to send
 * @param fds Descriptors to attach, or NULL
 * @param nfds How many, at most NVME_CPLANE_FDS_MAX
 *
 * @return 0 on success, -EPIPE when the peer is gone, negative errno on error
 */
static inline int
nvme_cplane_msg_send(int sock, const struct nvme_cplane_msg *msg, const int *fds, uint32_t nfds)
{
	return nvme_cplane_msg_send_flags(sock, msg, fds, nfds, 0);
}

/**
 * Send one message, or say that the peer is not reading
 *
 * For a single-threaded server, where a client that stops reading must not
 * stall every other connection. The socket buffer holds many replies, so
 * -EAGAIN means the client should be dropped.
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The message to send
 * @param fds Descriptors to attach, or NULL
 * @param nfds How many, at most NVME_CPLANE_FDS_MAX
 *
 * @return 0 on success, -EAGAIN when the peer is not reading, -EPIPE when the
 *         peer is gone, negative errno on error
 */
static inline int
nvme_cplane_msg_trysend(int sock, const struct nvme_cplane_msg *msg, const int *fds, uint32_t nfds)
{
	return nvme_cplane_msg_send_flags(sock, msg, fds, nfds, MSG_DONTWAIT);
}

/**
 * Close descriptors a receive installed, and forget them
 *
 * @param fds Descriptors as filled by a receive, or NULL
 * @param nfds How many; set to zero
 */
static inline void
nvme_cplane_fds_close(int *fds, uint32_t *nfds)
{
	if (!fds || !nfds) {
		return;
	}
	for (uint32_t i = 0; i < *nfds; ++i) {
		close(fds[i]);
	}
	*nfds = 0;
}

/**
 * Receive one message and the descriptors that came with it
 *
 * Received descriptors are installed whether or not they were asked for, so
 * with fds or nfds NULL they are closed here rather than leaked. A packet of
 * another size than a message, more than NVME_CPLANE_FDS_MAX descriptors, or
 * MSG_CTRUNC, which leaves a short list that looks complete, is refused with
 * -EPROTO after closing everything that arrived.
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg Pre-allocated message to fill
 * @param fds Pre-allocated array of NVME_CPLANE_FDS_MAX, or NULL to refuse any
 * @param nfds Set to how many descriptors arrived; NULL refuses any
 * @param flags Passed to recvmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -ENOTCONN when the peer is gone, whether it closed or
 *         went away with a reply unread, -EAGAIN when nothing has arrived and
 *         the socket would block or its receive timeout expired, negative errno
 *         on error; on error nfds is zero
 */
static inline int
nvme_cplane_msg_recv_flags(int sock, struct nvme_cplane_msg *msg, int *fds, uint32_t *nfds,
			   int flags)
{
	char control[CMSG_SPACE(sizeof(int) * NVME_CPLANE_FDS_MAX)] = {0};
	struct iovec iov  = {.iov_base = (void *)msg, .iov_len = sizeof(*msg)};
	struct msghdr hdr = {0};
	struct cmsghdr *cmsg;
	int got[NVME_CPLANE_FDS_MAX];
	uint32_t ngot = 0;
	int bad, excess = 0;
	ssize_t nbytes;

	if ((sock < 0) || !msg) {
		return -EINVAL;
	}
	if (nfds) {
		*nfds = 0;
	}

	hdr.msg_iov        = &iov;
	hdr.msg_iovlen     = 1;
	hdr.msg_control    = control;
	hdr.msg_controllen = sizeof(control);

	do {
		nbytes = recvmsg(sock, &hdr, MSG_CMSG_CLOEXEC | flags);
	} while ((nbytes < 0) && (errno == EINTR));
	if (nbytes < 0) {
		return (errno == ECONNRESET) ? -ENOTCONN : -errno;
	}
	if (!nbytes && !CMSG_FIRSTHDR(&hdr) && !(hdr.msg_flags & MSG_CTRUNC)) {
		return -ENOTCONN;
	}

	for (cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = upcie_ipc_cmsg_next(&hdr, cmsg)) {
		size_t n;

		if ((cmsg->cmsg_level != SOL_SOCKET) || (cmsg->cmsg_type != SCM_RIGHTS)) {
			continue;
		}
		n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < n; ++i) {
			int fd;

			memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
			if (ngot < NVME_CPLANE_FDS_MAX) {
				got[ngot++] = fd;
			} else {
				close(fd);
				excess = 1;
			}
		}
	}

	bad = excess || (hdr.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ||
	      (nbytes != (ssize_t)sizeof(*msg));
	if (bad || !fds || !nfds) {
		for (uint32_t i = 0; i < ngot; ++i) {
			close(got[i]);
		}
		if (bad) {
			UPCIE_DEBUG("FAILED: not a message; nbytes(%zd) flags(0x%x) excess(%d)",
				    nbytes, hdr.msg_flags, excess);
			return -EPROTO;
		}
		return 0;
	}

	*nfds = ngot;
	memcpy(fds, got, sizeof(int) * ngot);

	return 0;
}

/**
 * Receive one message, waiting for it
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg Pre-allocated message to fill
 * @param fds Pre-allocated array of NVME_CPLANE_FDS_MAX, or NULL to refuse any
 * @param nfds Set to how many descriptors arrived
 *
 * @return As nvme_cplane_msg_recv_flags()
 */
static inline int
nvme_cplane_msg_recv(int sock, struct nvme_cplane_msg *msg, int *fds, uint32_t *nfds)
{
	return nvme_cplane_msg_recv_flags(sock, msg, fds, nfds, 0);
}

/**
 * Receive one message when one has arrived, without waiting
 *
 * For a server multiplexing connections on one thread, calling it when the
 * socket is readable.
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg Pre-allocated message to fill
 * @param fds Pre-allocated array of NVME_CPLANE_FDS_MAX, or NULL to refuse any
 * @param nfds Set to how many descriptors arrived
 *
 * @return As nvme_cplane_msg_recv_flags(); -EAGAIN when nothing has arrived
 */
static inline int
nvme_cplane_msg_tryrecv(int sock, struct nvme_cplane_msg *msg, int *fds, uint32_t *nfds)
{
	return nvme_cplane_msg_recv_flags(sock, msg, fds, nfds, MSG_DONTWAIT);
}

/**
 * Ask a peer for something, with descriptors attached, and wait for its answer
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The request, replaced by the reply
 * @param send_fds Descriptors to attach to the request, or NULL
 * @param send_nfds How many, at most NVME_CPLANE_FDS_MAX
 * @param recv_fds Pre-allocated array of NVME_CPLANE_FDS_MAX, or NULL
 * @param recv_nfds Set to how many descriptors arrived with the reply
 *
 * @return 0 on success, the peer's status when it refused, negative errno on error;
 *         unless it is 0, any descriptors that arrived are closed and recv_nfds is zero.
 *         After -EAGAIN from a receive timeout the reply may still arrive, and
 *         no message says which request it answers, so drop the connection
 */
static inline int
nvme_cplane_request_with(int sock, struct nvme_cplane_msg *msg, const int *send_fds,
			 uint32_t send_nfds, int *recv_fds, uint32_t *recv_nfds)
{
	int err;

	msg->version = NVME_CPLANE_VERSION;
	msg->result  = 0;
	msg->nfds    = send_nfds;

	err = nvme_cplane_msg_send(sock, msg, send_fds, send_nfds);
	if (err) {
		return err;
	}

	err = nvme_cplane_msg_recv(sock, msg, recv_fds, recv_nfds);
	if (err) {
		return err;
	}

	if (msg->version != NVME_CPLANE_VERSION) {
		UPCIE_DEBUG("FAILED: peer speaks version(%u), this is version(%u)", msg->version,
			    NVME_CPLANE_VERSION);
		nvme_cplane_fds_close(recv_fds, recv_nfds);
		return -EPROTO;
	}
	if (msg->result) {
		nvme_cplane_fds_close(recv_fds, recv_nfds);
	}

	return msg->result;
}

/**
 * Ask a peer for something, sending nothing but the message
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The request, replaced by the reply
 * @param recv_fds Pre-allocated array of NVME_CPLANE_FDS_MAX, or NULL
 * @param recv_nfds Set to how many descriptors arrived with the reply
 *
 * @return As nvme_cplane_request_with()
 */
static inline int
nvme_cplane_request(int sock, struct nvme_cplane_msg *msg, int *recv_fds, uint32_t *recv_nfds)
{
	return nvme_cplane_request_with(sock, msg, NULL, 0, recv_fds, recv_nfds);
}

/**
 * Who is on the other end of a connection
 *
 * SO_PEERCRED is vouched for by the kernel, so the peer cannot claim a uid it
 * does not have. What to do with it is the server's policy.
 *
 * @param sock A connected unix socket
 * @param cred Pre-allocated credentials to fill
 *
 * @return 0 on success, negative errno on error
 */
static inline int
nvme_cplane_peer_cred(int sock, struct ucred *cred)
{
	socklen_t nbytes = sizeof(*cred);

	if ((sock < 0) || !cred) {
		return -EINVAL;
	}

	if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, cred, &nbytes)) {
		return -errno;
	}

	return 0;
}

/**
 * The third descriptor of an NVME_CPLANE_OP_INIT_CONNECTION reply, as a client keeps it
 */
struct nvme_cplane_iommu_handle {
	int fd;           ///< The iommufd or the type1 container
	uint32_t ioas_id; ///< The IOAS, with NVME_CPLANE_IOMMU_IOMMUFD
	uint8_t kind;     ///< An enum nvme_cplane_iommu
};

/**
 * Map memory of the caller's own at `iova`, in the server's address space
 *
 * The pages are pinned and counted against the caller's RLIMIT_MEMLOCK. The
 * IOVA must lie inside the IOMMU's aperture and outside its reserved ranges.
 *
 * @param iommu What the server passed
 * @param va Page-aligned start of the memory
 * @param nbytes Page-aligned length
 * @param iova Where the device reaches it
 *
 * @return 0 on success, -EEXIST when any of the range is taken, other negative
 *         errno on failure
 */
static inline int
nvme_cplane_iommu_map(const struct nvme_cplane_iommu_handle *iommu, void *va, size_t nbytes,
		      uint64_t iova)
{
	if (iommu->kind == NVME_CPLANE_IOMMU_TYPE1) {
		struct vfio_container container     = {.fd = iommu->fd};
		struct vfio_iommu_type1_dma_map map = {.argsz = sizeof(map)};

		map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
		map.vaddr = (uint64_t)va;
		map.iova  = iova;
		map.size  = nbytes;

		return vfio_iommu_map_dma(&container, &map) ? -errno : 0;
	}
	if (iommu->kind == NVME_CPLANE_IOMMU_IOMMUFD) {
		struct iommufd ctx = {.fd = iommu->fd, .ioas_id = iommu->ioas_id};

		return iommufd_ioas_map(&ctx, (uint64_t)va, nbytes,
					IOMMU_IOAS_MAP_FIXED_IOVA | IOMMU_IOAS_MAP_READABLE |
						IOMMU_IOAS_MAP_WRITEABLE,
					&iova);
	}

	return -EINVAL;
}

/**
 * Remove a mapping made by nvme_cplane_iommu_map()
 *
 * @return 0 on success, -ENOENT when nothing was mapped in the range, other negative
 *         errno on failure
 */
static inline int
nvme_cplane_iommu_unmap(const struct nvme_cplane_iommu_handle *iommu, uint64_t iova, size_t nbytes)
{
	if (iommu->kind == NVME_CPLANE_IOMMU_TYPE1) {
		struct vfio_container container         = {.fd = iommu->fd};
		struct vfio_iommu_type1_dma_unmap unmap = {.argsz = sizeof(unmap)};

		unmap.iova = iova;
		unmap.size = nbytes;

		if (vfio_iommu_unmap_dma(&container, &unmap)) {
			return -errno;
		}

		return unmap.size ? 0 : -ENOENT;
	}
	if (iommu->kind == NVME_CPLANE_IOMMU_IOMMUFD) {
		struct iommufd ctx = {.fd = iommu->fd, .ioas_id = iommu->ioas_id};

		return iommufd_ioas_unmap(&ctx, iova, nbytes);
	}

	return -EINVAL;
}

#endif /* __UPCIE_NVME_CPLANE_H */
