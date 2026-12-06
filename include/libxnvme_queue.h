/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * @file libxnvme_queue.h
 */

/**
 * Opaque Command Queue Handle created by xnvme_queue_create()
 *
 * @see xnvme_queue_create
 * @see xnvme_queue_delete
 *
 * @struct xnvme_queue
 */
struct xnvme_queue;

struct xnvme_cmd_ctx;

/**
 * Command Queue initialization flags, for xnvme_queue_init()
 *
 * @enum xnvme_queue_flags
 */
enum xnvme_queue_flags {
	XNVME_QUEUE_IOPOLL = 0x1,      ///< XNVME_QUEUE_IOPOLL: queue. is polled for completions
	XNVME_QUEUE_SQPOLL = 0x1 << 1, ///< XNVME_QUEUE_SQPOLL: queue. is polled for submissions
	/// XNVME_QUEUE_REAP: completions are reaped with xnvme_queue_reap(), no callback is called
	XNVME_QUEUE_REAP = 0x1 << 4,
};

/**
 * Options of a Command Queue, for xnvme_queue_create()
 *
 * Zero-initialize the struct and set what differs from the defaults, for example
 * `{.capacity = 64, .reap = true}`. A queue the caller places, at 'sq' or 'cq', lies in memory
 * registered with xnvme_buf_register() or xnvme_buf_register_dmabuf() with the device, starts on
 * a 4096-byte boundary and occupies contiguous device addresses, which a dma-buf registration and
 * memory from xnvme_buf_alloc() do. Placing a queue is supported on the upcie backend, for a
 * controller this process opened.
 *
 * @struct xnvme_queue_opts
 */
struct xnvme_queue_opts {
	uint32_t capacity; ///< Commands outstanding at most, a power of 2 within [1,2048]
	bool reap;   ///< Completions are taken with xnvme_queue_reap(), no callback is called
	bool iopoll; ///< The backend polls for completions
	bool sqpoll; ///< The backend polls for submissions

	/**
	 * Another device drives the queue pair, for example a kernel on a GPU, with what
	 * xnvme_queue_get_info() gives. xNVMe creates and deletes the pair and submits and reaps
	 * nothing on it. Requires 'sq' and 'cq', and no 'cq_mirror'.
	 */
	bool external;

	/**
	 * Where the submission queue lies, capacity + 1 entries of 64 bytes the CPU writes; NULL
	 * for xNVMe to allocate it
	 */
	void *sq;

	/**
	 * Where the controller writes completions, capacity + 1 entries of 16 bytes, zeroed; NULL
	 * for xNVMe to allocate it. Without 'cq_mirror' the CPU reads completions here.
	 */
	void *cq;

	/**
	 * Where the CPU reads completions when it cannot read 'cq', for example in GPU memory;
	 * NULL to read them at 'cq'. The caller keeps 'cq_mirror' a copy of 'cq', for example
	 * with a kernel on the GPU: it copies each entry in order once its phase tag in 'cq' says
	 * it is posted, and writes the entry's last 4 bytes, which hold the phase tag, after its
	 * first 12. Holds capacity + 1 entries of 16 bytes, starts on a 4096-byte boundary and is
	 * zeroed. Requires 'cq'.
	 */
	void *cq_mirror;
};

/**
 * Create a Command Queue for asynchronous command submission and completion
 *
 * How the queue delivers completions is fixed here. With 'reap' in 'opts', completed commands
 * are retrieved with xnvme_queue_reap(). Without it, xnvme_queue_poke() calls the callback
 * assigned with xnvme_queue_set_cb() for each of them. The CPU submits, rings the doorbells and
 * reaps also on a queue whose memory the caller placed.
 *
 * Delete the queue with xnvme_queue_delete(), and before unregistering or freeing the memory of
 * a placed queue.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle (::xnvme_dev) obtained with xnvme_dev_open_uri()
 * @param opts The queue's options, see ::xnvme_queue_opts
 * @param[out] queue Pointer-pointer to the ::xnvme_queue to create
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-EINVAL` for a
 * capacity out of range, 'cq_mirror' without 'cq', 'external' without both 'sq' and 'cq' or
 * with 'cq_mirror', or a placed queue that is not registered, not aligned or not contiguous;
 * `-ENOTSUP` for a placed queue on a backend other than upcie or on a controller served by
 * another process; `-ERANGE` for an external queue deeper than the controller allows; `-EPROTO`
 * for an external queue whose doorbells lie outside the first page from SQ0TDBL.
 *
 * @errno
 */
int
xnvme_queue_create(struct xnvme_dev *dev, const struct xnvme_queue_opts *opts,
		   struct xnvme_queue **queue);

/**
 * Delete a Command Queue created with xnvme_queue_create()
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param queue The queue to delete
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @destroys queue
 *
 * @errno
 */
int
xnvme_queue_delete(struct xnvme_queue *queue);

/**
 * Allocate a Command Queue for asynchronous command submission and completion
 *
 * The predecessor of xnvme_queue_create(), kept while callers move to it: the same as
 * xnvme_queue_create() with 'opts' setting 'capacity' and the flags, and no placed queue.
 *
 * How the queue delivers completions is fixed here. With ::XNVME_QUEUE_REAP in 'opts', completed
 * commands are retrieved with xnvme_queue_reap(). Without it, xnvme_queue_poke() calls the
 * callback assigned with xnvme_queue_set_cb() for each of them.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle (::xnvme_dev) obtained with xnvme_dev_open_uri()
 * @param capacity Maximum number of outstanding commands on the initialized queue, note that it
 * must be a power of 2 within the range [1,2048]
 * @param opts Queue flags, see ::xnvme_queue_flags
 * @param[out] queue Pointer-pointer to the ::xnvme_queue to initialize
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_queue_init(struct xnvme_dev *dev, uint16_t capacity, int opts, struct xnvme_queue **queue);

/**
 * Get the capacity of the given ::xnvme_queue
 *
 * @param queue Pointer to the ::xnvme_queue to query for capacity
 *
 * @return On success, capacity of given ::xnvme_queue text is returned. On error, 0 is returned
 * e.g. errors are silent
 */
uint32_t
xnvme_queue_get_capacity(struct xnvme_queue *queue);

/**
 * Get the number of outstanding commands on the given ::xnvme_queue
 *
 * @param queue Pointer to the ::xnvme_queue to query for outstanding commands
 *
 * @return On success, number of outstanding commands are returned. On error, 0 is returned e.g.
 * errors are silent
 */
uint32_t
xnvme_queue_get_outstanding(struct xnvme_queue *queue);

/**
 * Tear down the given ::xnvme_queue
 *
 * The predecessor of xnvme_queue_delete(), kept while callers move to it, and the same.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param queue Pointer to the ::xnvme_queue to tear down
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @destroys queue
 *
 * @errno
 */
int
xnvme_queue_term(struct xnvme_queue *queue);

/**
 * Process completions of commands on the given ::xnvme_queue
 *
 * Calls the callback of each completed command, see xnvme_queue_set_cb(). Set 'max' to limit
 * number of completions, 0 means no max. On a queue initialized with ::XNVME_QUEUE_REAP it
 * returns -EINVAL, and on a queue created with 'external' in its ::xnvme_queue_opts, -EPERM.
 *
 * @param queue Pointer to the ::xnvme_queue to poke for completions
 * @param max The max number of completions to complete
 *
 * @return On success, number of completions processed, may be 0. On error, negative `errno` is
 * returned.
 */
int
xnvme_queue_poke(struct xnvme_queue *queue, uint32_t max);

/**
 * Process outstanding commands on the given ::xnvme_queue until it is empty
 *
 * Calls xnvme_queue_poke() until no command is outstanding. On a queue initialized with
 * ::XNVME_QUEUE_REAP it returns -EINVAL, and on an external queue -EPERM, as xnvme_queue_poke()
 * does.
 *
 * @param queue Pointer to the ::xnvme_queue to wait/process commands on
 *
 * @return On success, number of commands processed, may be 0. On error, negative `errno` is
 * returned.
 */
int
xnvme_queue_drain(struct xnvme_queue *queue);

/**
 * Retrieve completed commands of the given ::xnvme_queue
 *
 * Stores a pointer to the command-context of each completed command in 'completions', up to
 * 'max' of them, and the number it stored in 'ncompleted', which is 0 when none have completed.
 * Each command-context carries the completion in `cpl` and the pointer assigned with
 * xnvme_cmd_ctx_set_data(), and is returned to the queue with xnvme_queue_put_cmd_ctx() or
 * submitted again. A command that failed is a completion like any other, with its status in
 * `cpl`.
 *
 * 'ncompleted' is assigned on every return, and the command-contexts it counts are handled as
 * those of a successful call, also when an error is returned. An error reports the state of the
 * queue, never the status of a command. Three errors leave the queue intact, and the caller
 * calls xnvme_queue_reap() again:
 *
 * - -EINTR: a signal interrupted the call
 * - -EAGAIN: the backend lacked the resources to submit or retrieve at the time
 * - -EBUSY: the device is busy, such as a controller being reset
 *
 * Any other error means the queue failed, and the queue is torn down with xnvme_queue_term().
 * The commands not handed back by then are indeterminate: they may or may not have been carried
 * out.
 *
 * Only a queue initialized with ::XNVME_QUEUE_REAP delivers completions this way, and no
 * callback is called on such a queue. For any other queue, and for a 'max' of 0,
 * xnvme_queue_reap() returns -EINVAL with 'ncompleted' 0.
 *
 * @param queue Pointer to the ::xnvme_queue to retrieve completed commands of
 * @arrparam[out] completions Array of at least 'max' pointers, receiving the command-contexts
 * @len_at{max} @nwritten_at{ncompleted}
 * @param max The most command-contexts to retrieve; must be above zero
 * @param[out] ncompleted The number of command-contexts stored in 'completions', may be 0;
 * assigned on every return
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned: -EINTR, -EAGAIN
 * or -EBUSY when the queue is intact and the call is to be repeated, -EINVAL for a queue
 * without ::XNVME_QUEUE_REAP or a 'max' of 0, -EPERM for a queue created with 'external' in its
 * ::xnvme_queue_opts, and any other when the queue failed.
 *
 * @errno partial
 */
int
xnvme_queue_reap(struct xnvme_queue *queue, struct xnvme_cmd_ctx **completions, uint32_t max,
		 uint32_t *ncompleted);

/**
 * Retrieve a command-context from the given queue for async. command execution with the queue
 *
 * @note The command-context is managed by the queue, thus, return it to the queue via
 * ::xnvme_queue_put_cmd_ctx
 *
 * @note This is not thread-safe
 *
 * @param queue Pointer to the ::xnvme_queue to retrieve a command-context for
 *
 * @return On success, a command-context is returned. On error, NULL is returned and `errno` is set
 * to indicate the error: `ENOMEM` when every command-context is in use, and `EPERM` on a queue
 * created with 'external' in its ::xnvme_queue_opts, since xNVMe submits nothing on it.
 */
struct xnvme_cmd_ctx *
xnvme_queue_get_cmd_ctx(struct xnvme_queue *queue);

/**
 * Hand back a command-context previously retrieve using ::xnvme_queue_get_cmd_ctx
 *
 * @note This function is not thread-safe
 *
 * @param queue Pointer to the ::xnvme_queue to hand back the command-context to
 * @param ctx Pointer to command context (::xnvme_cmd_ctx)
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_queue_put_cmd_ctx(struct xnvme_queue *queue, struct xnvme_cmd_ctx *ctx);

/**
 * Signature of function used with Command Queues for async. callback upon command-completion
 */
typedef void (*xnvme_queue_cb)(struct xnvme_cmd_ctx *ctx, void *opaque);

/**
 * Assign a callback-function and argument to be used with the ::xnvme_cmd_ctx of the queue
 *
 * The callback is kept in every command context of the queue, and invoked from
 * xnvme_queue_poke() and xnvme_queue_drain() for each command completed, until the queue is
 * terminated or the callback is assigned again. On a queue initialized with
 * ::XNVME_QUEUE_REAP it returns -EINVAL, as no callback is called on such a queue.
 *
 * @param queue The ::xnvme_queue to assign default callback function for
 * @param cb The callback function to use
 * @param cb_arg The callback argument to use
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @lifetime cb handle
 *
 * @errno
 */
int
xnvme_queue_set_cb(struct xnvme_queue *queue, xnvme_queue_cb cb, void *cb_arg);

/**
 * Get the completion event fd on the given ::xnvme_queue
 *
 * @param queue Pointer to the ::xnvme_queue to query for outstanding commands
 *
 * @return On success, an eventfd() file descriptor is returned. On error, negative `errno`
 * is returned.
 */
int
xnvme_queue_get_completion_fd(struct xnvme_queue *queue);

/**
 * The interface through which a queue reaches the device, see ::xnvme_queue_info
 *
 * One per asynchronous interface that '--async' selects; the values do not change.
 *
 * @enum xnvme_queue_iface
 */
enum xnvme_queue_iface {
	XNVME_QUEUE_IFACE_OTHER           = 0,  ///< An interface added after this enum
	XNVME_QUEUE_IFACE_NVME_PCIE       = 1,  ///< upcie: an NVMe queue pair; 'nvme' is valid
	XNVME_QUEUE_IFACE_EMU             = 2,  ///< emu
	XNVME_QUEUE_IFACE_THRPOOL         = 3,  ///< thrpool
	XNVME_QUEUE_IFACE_POSIX           = 4,  ///< posix
	XNVME_QUEUE_IFACE_LIBAIO          = 5,  ///< libaio
	XNVME_QUEUE_IFACE_IO_URING        = 6,  ///< io_uring
	XNVME_QUEUE_IFACE_IO_URING_CMD    = 7,  ///< io_uring_cmd
	XNVME_QUEUE_IFACE_IO_URING_DMABUF = 8,  ///< io_uring_dmabuf
	XNVME_QUEUE_IFACE_SPDK            = 9,  ///< spdk
	XNVME_QUEUE_IFACE_LIBVFN          = 10, ///< libvfn
	XNVME_QUEUE_IFACE_RDMA            = 11, ///< rdma
	XNVME_QUEUE_IFACE_IOCP            = 12, ///< iocp
	XNVME_QUEUE_IFACE_IOCP_TH         = 13, ///< iocp_th
	XNVME_QUEUE_IFACE_IO_RING         = 14, ///< io_ring
	XNVME_QUEUE_IFACE_KQUEUE          = 15, ///< kqueue
	XNVME_QUEUE_IFACE_NIL             = 16, ///< nil
};

/**
 * Where memory lies, see ::xnvme_mem_info
 *
 * @enum xnvme_mem_kind
 */
enum xnvme_mem_kind {
	XNVME_MEM_KIND_NONE   = 0, ///< Nothing is described
	XNVME_MEM_KIND_HOST   = 1, ///< System memory
	XNVME_MEM_KIND_DEVICE = 2, ///< Memory on a PCIe device, for example a GPU's VRAM
	XNVME_MEM_KIND_MMIO   = 3, ///< Registers in a BAR; written with aligned 32-bit stores
};

/**
 * A range of memory: where it lies, where it is addressed, and how another device imports it
 *
 * Laid out as uPCIe's struct upcie_mem_info, with the same values for 'kind'. A device given the
 * memory decides from the description whether it can reach it: memory of its own at 'va', host
 * memory where its mapping of host memory covers 'va', and memory of another device by importing
 * 'dmabuf_fd'. 'va' is an address of this process for HOST and MMIO, and of the owner for DEVICE,
 * as the owner's runtime gives it, for example a CUDA device pointer. 'dmabuf_fd' is a descriptor
 * of this process, valid as long as xNVMe holds the memory; a party that keeps the memory longer
 * duplicates it.
 *
 * xNVMe describes memory registered with xnvme_buf_register_dmabuf() as DEVICE with an 'owner'
 * of 0, since the registration does not say which device exported the dma-buf; a dma-buf of host
 * memory, such as one from udmabuf, is described as DEVICE too.
 *
 * @struct xnvme_mem_info
 */
struct xnvme_mem_info {
	uint32_t kind;   ///< Where it lies, see ::xnvme_mem_kind
	uint32_t owner;  ///< For DEVICE and MMIO, the device's PCI address; 0 when not known
	uint64_t va;     ///< Its start; 0 when not mapped in that address space
	uint64_t nbytes; ///< Its length
	uint64_t dmabuf_offset; ///< Where the start of 'va' lies in the dma-buf
	int32_t dmabuf_fd;      ///< A dma-buf holding it, or -1 when there is none
	uint32_t rsvd[3];       ///< Zero
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_mem_info) == 48, "Incorrect size")

/**
 * A queue as xnvme_queue_get_info() describes it
 *
 * 'iface' names how the queue reaches the device. Only a user-space driver of the queue needs
 * the rest: with ::XNVME_QUEUE_IFACE_NVME_PCIE, 'nvme' holds the queue pair laid out as uPCIe's
 * struct nvme_qpair_info, and for an external queue 'sq', 'cq' and 'doorbells' describe its
 * memory; otherwise they are zero. That is everything the program that drives an external queue
 * needs, and what a device turns the queue down by, for example when it reaches neither the
 * queue memory nor the doorbells. The program writes submission queue entries of 'sqe_nbytes'
 * into 'sq', writes the new tail at byte offset 'sqdb' of 'doorbells', and reaps completion queue
 * entries of 'cqe_nbytes' from 'cq', whose phase tag is 'phase' in the first pass over the
 * completion queue and alternates with each pass after it, then writes the new head at byte
 * offset 'cqdb' of 'doorbells'. It orders its entries before the tail with a store barrier.
 *
 * @struct xnvme_queue_info
 */
struct xnvme_queue_info {
	uint32_t iface;    ///< How the queue reaches the device, see ::xnvme_queue_iface
	uint32_t capacity; ///< Commands outstanding at most
	uint8_t reap;      ///< 1 when created with 'reap', see ::xnvme_queue_opts
	uint8_t iopoll;    ///< 1 when created with 'iopoll'
	uint8_t sqpoll;    ///< 1 when created with 'sqpoll'
	uint8_t external;  ///< 1 when created with 'external'
	uint8_t rsvd[20];  ///< Zero

	struct {
		uint32_t qid;        ///< The identifier of the queue pair at the controller
		uint32_t depth;      ///< The number of entries in each of the two queues
		uint16_t sqe_nbytes; ///< The length of a submission queue entry
		uint16_t cqe_nbytes; ///< The length of a completion queue entry
		uint32_t sqdb;    ///< Byte offset of the SQ tail doorbell in the doorbell dma-buf
		uint32_t cqdb;    ///< Byte offset of the CQ head doorbell in the doorbell dma-buf
		uint32_t phase;   ///< The phase tag of the completions of the first pass, 1
		uint32_t rsvd[2]; ///< Zero
	} nvme;                   ///< Valid with ::XNVME_QUEUE_IFACE_NVME_PCIE, zero otherwise

	struct xnvme_mem_info sq;        ///< The submission queue; external only
	struct xnvme_mem_info cq;        ///< The completion queue; external only
	struct xnvme_mem_info doorbells; ///< The page of doorbells from SQ0TDBL; external only
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_queue_info) == 208, "Incorrect size")

/**
 * Describe the given queue
 *
 * Works on a queue of any backend. For an external queue, the description is everything the
 * program that drives it needs, see ::xnvme_queue_info; delete the queue with
 * xnvme_queue_delete() once that program has stopped, and before unregistering the memory of its
 * queues, since the controller aborts the commands it has submitted and not reaped.
 *
 * @param queue The queue to describe
 * @param[out] info The queue's description
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_queue_get_info(struct xnvme_queue *queue, struct xnvme_queue_info *info);
