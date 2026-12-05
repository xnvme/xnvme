// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_IOQPAIR_H
#define __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_IOQPAIR_H
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_be_upcie.h>

struct xnvme_be_upcie_cplane_serve_ioqpair {
	struct nvme_qpair qpair;
	struct xnvme_be_upcie_qpair_offsets offsets; ///< Where the heap holds it
	int foreign;                                 ///< In client memory
	int dev;                                     ///< Index of its controller
	int in_reg;                                  ///< Lies in a client registration
	uint64_t reg_desc_offset;                    ///< That registration, where in_reg
};

/**
 * Create an I/O queue pair of `depth` entries on `dev` for a client
 *
 * @param held Filled with what it takes to give the pair back
 * @param out Filled with what the client is told
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_ioqpair_alloc(struct xnvme_dev *dev, uint16_t depth,
					  struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					  struct nvme_ioqpair *out);

/**
 * Create an I/O queue pair of `depth` entries on `dev` in memory a client registered
 *
 * @param sq_addr The submission queue's device address
 * @param cq_addr The completion queue's device address
 * @param held Filled with what it takes to give the pair back
 * @param qid Set to the identifier the controller was given
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_ioqpair_alloc_at(struct xnvme_dev *dev, uint64_t sq_addr,
					     uint64_t cq_addr, uint16_t depth,
					     struct xnvme_be_upcie_cplane_serve_ioqpair *held,
					     uint32_t *qid);

/**
 * Create an I/O queue pair of `depth` entries on `dev`, its completion queue at `cq_addr` and
 * its submission queue in the heap
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_ioqpair_alloc_cq_at(struct xnvme_dev *dev, uint64_t cq_addr,
						uint16_t depth,
						struct xnvme_be_upcie_cplane_serve_ioqpair *held,
						struct nvme_ioqpair *out);

/**
 * Delete a queue pair from xnvme_be_upcie_cplane_serve_ioqpair_alloc() and free its memory
 *
 * `held` is cleared even when the controller refuses, which leaves its memory
 * allocated for as long as the server runs.
 *
 * @return 0 on success, negative errno on error
 */
int
xnvme_be_upcie_cplane_serve_ioqpair_free(struct xnvme_dev *dev,
					 struct xnvme_be_upcie_cplane_serve_ioqpair *held);

#endif /* XNVME_BE_UPCIE_ENABLED */
#endif /* __INTERNAL_XNVME_BE_UPCIE_CPLANE_SERVE_IOQPAIR_H */
