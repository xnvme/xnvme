// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef QUBLK_H
#define QUBLK_H

#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>

#include <linux/ioctl.h>
#include <linux/ublk_cmd.h>
#include <liburing.h>
#include <libxnvme.h>
#include <xnvme_cuse.h>

/**
 * The most entries an io_uring can have: the kernel's IORING_MAX_ENTRIES, which
 * is not exported to user space
 */
#define QUBLK_MAX_RING_ENTRIES 32768

/**
 * The most blocks one Write Zeroes covers: its block count is 16-bit, 0-based
 */
#define QUBLK_WRITE_ZEROES_MAX_LBAS (1u << 16)

// User copy (kernel 6.5) ABI for older headers; GET_FEATURES says whether the kernel has it
#ifndef UBLK_F_USER_COPY
#define UBLK_F_USER_COPY (1UL << 7)
#define UBLK_IO_BUF_BITS 25
#define UBLK_TAG_OFF     UBLK_IO_BUF_BITS
#define UBLK_TAG_BITS    16
#define UBLK_QID_OFF     (UBLK_TAG_OFF + UBLK_TAG_BITS)
#endif

// DEL_DEV_ASYNC (kernel 6.9) for older headers; an older kernel fails the command
#ifndef UBLK_U_CMD_DEL_DEV_ASYNC
#define UBLK_U_CMD_DEL_DEV_ASYNC _IOR('u', 0x14, struct ublksrv_ctrl_cmd)
#endif

struct qublk_dev;
struct qublk_queue;
struct qublk_thread;

struct qublk_io {
	uint16_t tag;
	void *buf;
	const struct ublksrv_io_desc *iod;
	struct qublk_queue *q;
	uint64_t zone_append_lba; ///< Sector a zone append landed on, else 0
	uint8_t err_logged;       ///< The request's failure is printed or counted as suppressed
};

struct qublk_queue {
	int q_id;
	uint32_t depth;
	uint32_t slot; ///< Index in 'thread->queues' and the fixed-file index of the ublkc fd
	struct ublksrv_io_desc *iod_arr;
	size_t iod_arr_bytes;
	struct xnvme_queue *xq;
	struct qublk_io *ios;
	struct qublk_dev *dev;
	struct qublk_thread *thread;

	// Rate limit of the failed-request lines, as the kernel's pr_err_ratelimited()
	uint64_t err_begin;   ///< CLOCK_MONOTONIC ns the window began; 0 before the first failure
	uint32_t err_printed; ///< Lines printed in the window
	uint32_t err_missed;  ///< Lines suppressed since the last summary
};

struct qublk_thread {
	int cpu; ///< -1 when unpinned
	struct io_uring ring;
	struct qublk_queue **queues;
	uint32_t nqueues;
	sem_t *io_ready;
	pthread_t tid;
	int init_rc;
};

struct qublk_dev {
	const char *uri;
	int ctrl_fd;
	int ublkc_fd;
	int dev_id;
	uint32_t nqueues;
	uint32_t qdepth;
	uint32_t max_io_buf;
	uint64_t flags;
	struct xnvme_dev *xdev;
	const struct xnvme_geo *geo;
	uint8_t lba_shift;
	// Queue limits as the kernel's nvme_update_disk_info(), sizes as shifts
	uint8_t physical_bs_shift;
	uint8_t io_min_shift;
	uint8_t io_opt_shift;   ///< The physical block size when there is no optimal size
	uint32_t chunk_sectors; ///< NOIOB in 512 B sectors, zero when not used
	uint8_t has_vwc;
	uint8_t has_fua;
	uint8_t has_dsm;              ///< DISCARD is served as Dataset Management deallocate
	uint32_t max_discard_sectors; ///< Largest DISCARD advertised, in 512 B sectors
	uint8_t has_write_zeroes;     ///< WRITE_ZEROES is served as Write Zeroes
	uint8_t wz_deac;              ///< Write Zeroes sets DEAC, as the kernel's NVME_NS_DEAC
	uint32_t max_write_zeroes_sectors; ///< Largest WRITE_ZEROES advertised, in 512 B sectors
	uint8_t user_copy; ///< UBLK_F_USER_COPY: data moves via pread()/pwrite() on ublkc_fd
	uint8_t added;
	uint8_t started;
	uint8_t add_retry; ///< ADD_DEV retries EEXIST: serve just deleted the device with this id

	// Zoned serving (zoned.c); the geometry is in 512 B sectors and valid when 'zoned'
	uint8_t zoned;
	uint32_t zone_sectors;
	uint32_t nr_zones;
	uint32_t max_open;
	uint32_t max_active;
	uint32_t max_append_sectors;
	struct qublk_queue *queues;
	volatile sig_atomic_t stop;

	uint8_t cuse;                   ///< Set while /dev/ublkb<dev_id>-nvme is served
	struct xnvme_cuse cuse_session; ///< The CUSE session serving it
};

#endif
