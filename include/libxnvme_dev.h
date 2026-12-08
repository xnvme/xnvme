/**
 * SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * @file libxnvme_dev.h
 */

enum xnvme_enumerate_action {
	XNVME_ENUMERATE_DEV_KEEP_OPEN = 0x0, ///< Keep device-handle open after callback returns
	XNVME_ENUMERATE_DEV_CLOSE     = 0x1  ///< Close device-handle when callback returns
};

/**
 * Opaque device handle.
 *
 * @see xnvme_dev_open_uri()
 *
 * @struct xnvme_dev
 */
struct xnvme_dev;

/**
 * Signature of callback function used with 'xnvme_enumerate', invoked for each discovered device
 *
 * The callback function signals whether the device-handle it receives should be closed, that is,
 * the platform will invoke 'xnvme_dev_close()' after the callback returns, or kept open. In the
 * latter case it is up to the user to invoke 'xnvme_dev_close()' on the device-handle.
 *
 * Each signal is represented by the enum #xnvme_enumerate_action, and the values
 * XNVME_ENUMERATE_DEV_KEEP_OPEN or XNVME_ENUMERATE_DEV_CLOSE.
 */
typedef int (*xnvme_enumerate_cb)(struct xnvme_dev *dev, void *cb_args);

/**
 * enumerate devices
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param sys_uri URI of the system to enumerate, when NULL, localhost/PCIe
 * @param opts Options for instrumenting the runtime during enumeration, NULL for the defaults
 * @param cb_func Callback function to invoke for each yielded device
 * @param cb_args Arguments passed to the callback function
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @nullable sys_uri opts
 * @lifetime cb_func call
 * @errno
 */
int
xnvme_enumerate(const char *sys_uri, struct xnvme_opts *opts, xnvme_enumerate_cb cb_func,
		void *cb_args);

/**
 * Derive the geometry of the given device
 *
 * This is done through a sequence of NVMe controller-register-reads,
 * identify-controller/namespace commands, sysfs-probes, and ioctl()/stat()/
 * fstat() system calls. The system-interface and methods utilized are
 * backend-specific.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @errno
 */
int
xnvme_dev_derive_geo(struct xnvme_dev *dev);

/**
 * Returns the geometry of the given device
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return The geometry (struct xnvme_geo) of given device handle
 */
const struct xnvme_geo *
xnvme_dev_get_geo(const struct xnvme_dev *dev);

/**
 * Returns the NVMe identify controller structure associated with the given
 * device
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, pointer to namespace structure. On error, NULL is
 * returned and `errno` is set to indicate the error
 */
const struct xnvme_spec_base_identify_controller *
xnvme_dev_get_ctrlr(const struct xnvme_dev *dev);

/**
 * Returns the NVMe identify controller structure specific to the Command Set
 * and Namespace associated with the given device
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, pointer to namespace structure. On error, NULL is
 * returned and `errno` is set to indicate the error
 */
const struct xnvme_spec_base_identify_controller *
xnvme_dev_get_ctrlr_css(const struct xnvme_dev *dev);

/**
 * Returns the NVMe identify namespace structure associated with the given
 * device
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, pointer to namespace structure. On error, NULL is
 * returned and `errno` is set to indicate the error
 */
const struct xnvme_spec_nvm_identify_namespace *
xnvme_dev_get_ns(const struct xnvme_dev *dev);

/**
 * Returns the NVMe identify namespace structure specific to the Command Set and
 * Namespace associated with the given device
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, pointer to namespace structure. On error, NULL is
 * returned and `errno` is set to indicate the error
 */
const struct xnvme_spec_nvm_identify_namespace *
xnvme_dev_get_ns_css(const struct xnvme_dev *dev);

/**
 * Returns the NVMe namespace identifier associated with the given `dev`
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, NVMe namespace identifier is returned
 */
uint32_t
xnvme_dev_get_nsid(const struct xnvme_dev *dev);

/**
 * Returns the NVMe Command Set Identifier associated with the given `dev`
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, NVMe Command Set Identifier is returned
 */
uint8_t
xnvme_dev_get_csi(const struct xnvme_dev *dev);

/**
 * Returns the representation of device identifier once decoded from
 * text-representation for the given `dev`
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, device identifier is returned
 */
const struct xnvme_ident *
xnvme_dev_get_ident(const struct xnvme_dev *dev);

/**
 * Returns the opts struct for the given `dev`
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, device options are returned
 */
const struct xnvme_opts *
xnvme_dev_get_opts(const struct xnvme_dev *dev);

/**
 * Returns the internal backend state of the given `dev`
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return On success, the internal backend state is returned.
 */
const void *
xnvme_dev_get_be_state(const struct xnvme_dev *dev);

/**
 * Returns the sector-shift-width of the device, that is, the value used for
 * converting block-device offset to lba, and vice-versa
 *
 * lba = ofz >> ssw
 * ofz = lba << ssw
 *
 * @return On success, the ssw is returned.
 */
uint64_t
xnvme_dev_get_ssw(const struct xnvme_dev *dev);

/**
 * Creates a device handle (::xnvme_dev) based on the given device-uri
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev_uri File path "/dev/nvme0n1" or "0000:04.01"
 * @param opts Options for library backend and system-interfaces, NULL for the defaults
 * @param[out] dev Pointer-pointer to the ::xnvme_dev to open; NULL on error
 *
 * @return On success, 0 is returned. On error, negative `errno` is returned.
 *
 * @nullable opts
 * @errno
 */
int
xnvme_dev_open_uri(const char *dev_uri, struct xnvme_opts *opts, struct xnvme_dev **dev);

/**
 * Destroy the given device handle (::xnvme_dev)
 *
 * @note Control plane: serialised with the other control-plane calls, not with I/O on the
 * same device, queue or buffer; see Thread Safety in the API documentation
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @destroys dev
 */
void
xnvme_dev_close(struct xnvme_dev *dev);

/** The most bytes of a log page that ::xnvme_dev_event carries */
#define XNVME_DEV_EVENT_LOG_NBYTES 4096

/**
 * The kind of an event of xnvme_dev_event_get()
 */
enum xnvme_dev_event_kind {
	XNVME_DEV_EVENT_ASYNC   = 1, ///< The controller completed an Asynchronous Event Request
	XNVME_DEV_EVENT_REMOVED = 2, ///< The controller was removed; its commands fail
	XNVME_DEV_EVENT_FAILED  = 3, ///< The controller failed; its commands fail
	XNVME_DEV_EVENT_RESET   = 4, ///< The controller was reset; the I/O queues on it are gone
};

/**
 * An event of the controller of a device, as xnvme_dev_event_get() gives it
 */
struct xnvme_dev_event {
	uint32_t kind;       ///< An ::xnvme_dev_event_kind
	uint32_t cdw0;       ///< ASYNC: Dword 0 of the completion: type, information and log page
	uint32_t log_nbytes; ///< ASYNC: bytes read into 'log'; 0 when none was read
	uint32_t rsvd;
	uint8_t log[XNVME_DEV_EVENT_LOG_NBYTES]; ///< ASYNC: the log page cdw0 names
};

/**
 * A file descriptor that polls readable while an event of the controller of `dev` may wait
 *
 * Poll it for POLLIN, then call xnvme_dev_event_get() until it returns -EAGAIN; the descriptor
 * may also poll readable when no event waits. It belongs to `dev`; do not close it.
 *
 * Events are given by the server of the ``upcie`` backend, ``xnvme homi serve``. A process that
 * opens a controller without ``--homi-id`` serves it to itself, and has no descriptor to poll;
 * it calls xnvme_dev_event_get() instead.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 *
 * @return The descriptor on success. On error, negative `errno`: -ENOSYS for a backend without
 *         events, -ENOTSUP for a controller that this process serves to itself, -ENOTCONN when
 *         the process is not connected to the server
 *
 * @errno
 */
int
xnvme_dev_event_fd(struct xnvme_dev *dev);

/**
 * Take the oldest event of the controller of `dev`
 *
 * The events are the controller's: devices opened on namespaces of one controller take from one
 * queue of them. The queue holds 16 events. An ::XNVME_DEV_EVENT_ASYNC arriving when it is full
 * is dropped; a removal, failure or reset arriving then is returned once the queue is empty. With
 * ::XNVME_DEV_EVENT_ASYNC, the server read the log page that the event names, and so the
 * controller reports that type of event again, for the Error Information (the newest entry),
 * SMART / Health Information, Firmware Slot Information and Changed Namespace List log pages.
 * For any other log page, log_nbytes is 0, and the caller reads the log page, with Retain
 * Asynchronous Event cleared, for the controller to report that type of event again.
 *
 * @param dev Device handle obtained with xnvme_dev_open_uri()
 * @param[out] event The event
 *
 * @return On success, 0 is returned. On error, negative `errno`: -EAGAIN when no event waits,
 *         -ENOTCONN when no event waits and the server has ended the connection, -ENOSYS for a
 *         backend without events, -ENOTSUP for a controller the process opened to serve it
 *
 * @errno
 */
int
xnvme_dev_event_get(struct xnvme_dev *dev, struct xnvme_dev_event *event);
