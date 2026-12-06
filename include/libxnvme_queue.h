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
 * capacity out of range, 'cq_mirror' without 'cq', or a placed queue that is not registered,
 * not aligned or not contiguous; `-ENOTSUP` for a placed queue on a backend other than upcie or
 * on a controller served by another process.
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
 * returns -EINVAL.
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
 * ::XNVME_QUEUE_REAP it returns -EINVAL, as xnvme_queue_poke() does.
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
 * without ::XNVME_QUEUE_REAP or a 'max' of 0, and any other when the queue failed.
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
 * to indicate the error.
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
 * A queue pair that a program other than the CPU drives, as that program needs to know it
 *
 * xnvme_queue_desc_create() fills it in. The program that drives the queue pair, for example a
 * kernel on a GPU, writes submission queue entries into the submission queue, writes the new tail
 * to the doorbell at byte offset 'sqdb' of the dma-buf from xnvme_queue_desc_doorbells(), and
 * reaps completion queue entries, whose phase tag is 'phase' in the first pass over the
 * completion queue and alternates with each pass after it. The doorbell at byte offset 'cqdb'
 * takes the new completion queue head.
 *
 * @struct xnvme_queue_desc
 */
struct xnvme_queue_desc {
	uint32_t qid;     ///< The identifier of the queue pair at the controller
	uint32_t depth;   ///< The number of entries in each of the two queues
	uint32_t sqdb;    ///< Byte offset of the SQ tail doorbell in the doorbell dma-buf
	uint32_t cqdb;    ///< Byte offset of the CQ head doorbell in the doorbell dma-buf
	uint32_t phase;   ///< The phase tag of the completions of the first pass, 1
	uint32_t rsvd[3]; ///< Zero
};

/**
 * Export the page of the controller's registers that holds the queue doorbells, as a dma-buf
 *
 * The program that drives a queue pair from xnvme_queue_desc_create() imports the dma-buf into its
 * own address space and writes the doorbells at the offsets the ::xnvme_queue_desc names. The CPU
 * cannot map the dma-buf: vfio-pci exports it for importers such as GPUs. Close the file
 * descriptor when it is no longer needed; the importer keeps its own reference.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param[out] nbytes The size of the dma-buf
 *
 * @return On success, the dma-buf file descriptor is returned. On error, negative `errno` is
 * returned; `-ENOSYS` when the backend is not upcie, `-ENOTSUP` when the controller is not
 * attached through a vfio-pci cdev, is served by another process, or the kernel cannot export
 * a BAR as a dma-buf.
 *
 * @errno
 */
int
xnvme_queue_desc_doorbells(struct xnvme_dev *dev, size_t *nbytes);

/**
 * Create an I/O queue pair in memory the caller provides, for a program other than the CPU
 *
 * The submission queue at 'sq' takes 'depth' entries of 64 bytes, and the completion queue at
 * 'cq' 'depth' entries of 16 bytes. Each must lie in memory registered with xnvme_buf_register()
 * or xnvme_buf_register_dmabuf(), start on a 4096-byte boundary, and occupy contiguous device
 * addresses, which a dma-buf registration and memory from xnvme_buf_alloc() do. Zero the
 * completion queue before the call, since an entry whose phase tag is 1 reads as a completion.
 * xNVMe neither reads nor writes either queue.
 *
 * Delete the queue pair with xnvme_queue_desc_delete() before unregistering its memory and before
 * closing the device.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param sq The submission queue
 * @param cq The completion queue
 * @param depth The number of entries in each queue, at least 2 and at most the controller's
 * maximum, CAP.MQES + 1
 * @param[out] desc The queue pair, as the program that drives it needs to know it
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned; `-ENOSYS` when the
 * backend is not upcie, `-ENOTSUP` when the controller is served by another process, `-EINVAL`
 * when a queue is not registered, not aligned or not contiguous, `-ERANGE` for a depth out of
 * range, `-EBUSY` when the controller has no free queue identifier, and `-EPROTO` when the
 * doorbells of the queue identifier lie outside the exported page.
 *
 * @errno
 */
int
xnvme_queue_desc_create(struct xnvme_dev *dev, void *sq, void *cq, uint32_t depth,
			struct xnvme_queue_desc *desc);

/**
 * Delete a queue pair created with xnvme_queue_desc_create()
 *
 * Stop the program driving the queue pair first: commands it has submitted and not reaped are
 * aborted by the controller.
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev The device handle the queue pair was created with
 * @param desc The queue pair
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_queue_desc_delete(struct xnvme_dev *dev, const struct xnvme_queue_desc *desc);
