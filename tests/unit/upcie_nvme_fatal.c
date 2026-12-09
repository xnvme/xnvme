// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller paths on registers in host memory
 * =================================================
 *
 * The reset: -ENOTSUP for a CAP.MPSMIN above 0, after the wait for CSTS.RDY=0 and with CC.EN left
 * at 0.
 *
 * The three waits on CSTS: -ENODEV at once for all ones, -EIO at once for CSTS.CFS under the wait
 * for CSTS.RDY=1 or for CSTS.SHST=complete, and only once the time is up under the wait for
 * CSTS.RDY=0.
 *
 * Bus Master, in a configuration space held by a memfd: nvme_controller_open() sets it
 * only once CSTS.RDY=0 was seen; when the open fails later it clears it and releases the admin
 * queue, or returns -EBUSY with the queue left allocated when the configuration space takes no
 * write. nvme_controller_close() with CSTS.RDY stuck does the same.
 *
 * No device is needed, and no thread plays the controller: the registers do not change during a
 * case.
 */
#include <xnvme_be_upcie.h>
#include <time.h>

#define CAP_TO 1      ///< CAP.TO in units of 500 ms
#define CAP_MPSMIN 48 ///< Bit offset of CAP.MPSMIN
#define WAIT_MS 200   ///< Time given to a wait on CSTS

#define CSTS_RDY 0x1u
#define CSTS_CFS 0x2u
#define CSTS_SHST_COMPLETE ((uint32_t)NVME_CSTS_SHST_COMPLETE << 2)

#define CONFIG_NBYTES 64      ///< Size of the header of a configuration space
#define CONFIG_AT 0x1000      ///< Where a case puts a configuration space that is not at offset 0
#define NO_BDF "no-such-func" ///< Not an address: no function is found by it

#define HEAP_NBYTES (16UL << 20) ///< Host memory under the heap the queues are taken from

/// Memory decode, I/O decode, SERR# with and without Bus Master; what follows uio_pci_generic
#define COMMAND_MASTER_OFF 0x0103
#define COMMAND_MASTER_ON 0x0107

static uint8_t *
bar0_map(uint64_t cap, uint32_t csts)
{
	uint8_t *bar0 =
		mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	assert(bar0 != MAP_FAILED);
	*(volatile uint64_t *)bar0 = cap;
	mmio_write32(bar0, NVME_REG_CSTS, csts);

	return bar0;
}

/**
 * Reset a controller reporting the given CAP.MPSMIN and CSTS, and compare the result
 *
 * CC is checked as well: the reset must leave CC.EN=0 whatever it returns.
 */
static int
reset_expect(const char *what, uint8_t mpsmin, uint32_t csts, int expected)
{
	struct nvme_controller ctrlr = {0};
	uint64_t cap = ((uint64_t)CAP_TO << 24) | ((uint64_t)mpsmin << CAP_MPSMIN);
	uint64_t cap_out = ~0ULL;
	uint8_t *bar0 = bar0_map(cap, csts);
	uint32_t cc;
	int err;

	// As a controller left enabled by a previous user
	nvme_mmio_cc_write(bar0, nvme_reg_cc_set_en(0, 0x1));

	err = nvme_controller_reset_via_bar0(&ctrlr, bar0, &cap_out);
	cc = nvme_mmio_cc_read(bar0);
	munmap(bar0, 0x1000);

	if (err != expected || nvme_reg_cc_get_en(cc) || (!err && cap_out != cap) ||
	    (err && cap_out != ~0ULL)) {
		printf("FAILED: reset of %s; err(%d) expected(%d) cc(0x%08" PRIx32
		       ") cap(0x%016" PRIx64 ") cap_out(0x%016" PRIx64 ")\n",
		       what, err, expected, cc, cap, cap_out);
		return 1;
	}

	printf("PASSED: reset of %s; err(%d) cc(0x%08" PRIx32 ")\n", what, err, cc);
	return 0;
}

/**
 * A removed controller reads every register as all ones, CAP.MPSMIN=15 among them; the reset
 * reports the removal, not an unsupported page size
 */
static int
test_reset_removed(void)
{
	struct nvme_controller ctrlr = {0};
	uint64_t cap_out = 0;
	uint8_t *bar0 = bar0_map(~0ULL, ~0U);
	int err;

	memset(bar0, 0xff, 0x1000);

	err = nvme_controller_reset_via_bar0(&ctrlr, bar0, &cap_out);
	munmap(bar0, 0x1000);

	if (err != -ENODEV || cap_out) {
		printf("FAILED: reset of a removed controller; err(%d) expected(%d) "
		       "cap_out(0x%016" PRIx64 ")\n",
		       err, -ENODEV, cap_out);
		return 1;
	}

	printf("PASSED: reset of a removed controller; err(%d)\n", err);
	return 0;
}

/**
 * Run one of the waits on a CSTS that does not change, and compare the result and the time taken
 *
 * With 'at_once' the wait must return well before WAIT_MS, on what the first read says; without
 * it the wait must have lasted WAIT_MS.
 */
static int
wait_expect(const char *name, int (*wait)(void *mmio, int timeout_ms), uint32_t csts, int expected,
	    int at_once)
{
	uint8_t *bar0 = bar0_map(0, csts);
	struct timespec begin, end;
	int64_t elapsed_us;
	int err;

	clock_gettime(CLOCK_MONOTONIC, &begin);
	err = wait(bar0, WAIT_MS);
	clock_gettime(CLOCK_MONOTONIC, &end);
	munmap(bar0, 0x1000);

	elapsed_us = (int64_t)(end.tv_sec - begin.tv_sec) * 1000000 +
		     (end.tv_nsec - begin.tv_nsec) / 1000;

	if (err != expected || (at_once && elapsed_us >= WAIT_MS * 1000 / 2) ||
	    (!at_once && elapsed_us < WAIT_MS * 1000)) {
		printf("FAILED: %s with CSTS=0x%08" PRIx32 "; err(%d) expected(%d) "
		       "elapsed_us(%" PRId64 ") at_once(%d)\n",
		       name, csts, err, expected, elapsed_us, at_once);
		return 1;
	}

	printf("PASSED: %s with CSTS=0x%08" PRIx32 "; err(%d) elapsed_us(%" PRId64 ")\n", name,
	       csts, err, elapsed_us);
	return 0;
}

static int
test_wait_until_ready(void)
{
	const char *name = "wait for CSTS.RDY=1";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_RDY, 0, 1);
	// CSTS.RDY is what is waited for; CSTS.CFS next to it does not undo it
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_RDY | CSTS_CFS, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_CFS, -EIO, 1);
	// All ones has CSTS.RDY set; it is not a ready controller
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, 0x0, -ETIMEDOUT, 0);

	return failed;
}

static int
test_wait_until_not_ready(void)
{
	const char *name = "wait for CSTS.RDY=0";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, 0x0, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_CFS, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_RDY, -ETIMEDOUT, 0);
	// CSTS.CFS does not end the wait, a controller being disabled may still report it
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_RDY | CSTS_CFS, -EIO,
			      0);

	return failed;
}

static int
test_wait_until_shutdown_complete(void)
{
	const char *name = "wait for CSTS.SHST=complete";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_SHST_COMPLETE, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_CFS | CSTS_SHST_COMPLETE, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_CFS, -EIO, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete, CSTS_RDY,
			      -ETIMEDOUT, 0);

	return failed;
}

/**
 * A memfd holding a configuration space at 'offset', every byte of it set apart from the
 * command register
 */
static int
config_create(off_t offset, uint16_t command)
{
	uint8_t config[CONFIG_NBYTES];
	int fd = memfd_create("config", MFD_ALLOW_SEALING);

	assert(fd >= 0);
	memset(config, 0xa5, sizeof(config));
	memcpy(config + PCI_COMMAND, &command, sizeof(command));
	assert(pwrite(fd, config, sizeof(config), offset) == (ssize_t)sizeof(config));

	return fd;
}

/**
 * Compare the command register with 'expected', and every other byte with what config_create()
 * wrote
 */
static int
config_check(int fd, off_t offset, uint16_t expected)
{
	uint8_t config[CONFIG_NBYTES];
	uint16_t command;

	assert(pread(fd, config, sizeof(config), offset) == (ssize_t)sizeof(config));
	memcpy(&command, config + PCI_COMMAND, sizeof(command));
	if (command != expected) {
		printf("  command(0x%04" PRIx16 ") expected(0x%04" PRIx16 ")\n", command,
		       expected);
		return 1;
	}

	for (size_t i = 0; i < sizeof(config); ++i) {
		if ((i < PCI_COMMAND || i >= PCI_COMMAND + sizeof(command)) && config[i] != 0xa5) {
			printf("  config[%zu] is 0x%02" PRIx8 "\n", i, config[i]);
			return 1;
		}
	}

	return 0;
}

static int
test_bus_master(off_t offset)
{
	// Each value twice: the second finds the bit as wanted
	const int steps[] = {0, 0, 1, 1};
	int fd = config_create(offset, COMMAND_MASTER_ON);

	for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
		int err = pci_config_bus_master_set(fd, offset, steps[i]);

		if (err ||
		    config_check(fd, offset, steps[i] ? COMMAND_MASTER_ON : COMMAND_MASTER_OFF)) {
			printf("FAILED: Bus Master of a configuration space at offset 0x%jx, step "
			       "%zu to %d; err(%d)\n",
			       (intmax_t)offset, i, steps[i], err);
			close(fd);
			return 1;
		}
	}
	close(fd);

	printf("PASSED: Bus Master of a configuration space at offset 0x%jx is cleared and set, "
	       "the rest is left\n",
	       (intmax_t)offset);
	return 0;
}

/**
 * A configuration space that cannot be read or written is an error, not a Bus Master taken as
 * cleared
 */
static int
test_bus_master_errors(void)
{
	int fd = memfd_create("config", 0);
	char path[64];
	int failed = 0;
	int rdonly;
	int err;

	assert(fd >= 0);

	// Nothing to read at the command register
	err = pci_config_bus_master_set(fd, 0, 0);
	if (err != -EIO) {
		printf("FAILED: Bus Master of an empty file; err(%d) expected(%d)\n", err, -EIO);
		failed = 1;
	}
	close(fd);

	err = pci_config_bus_master_set(-1, 0, 0);
	if (err != -EBADF) {
		printf("FAILED: Bus Master of a closed fd; err(%d) expected(%d)\n", err, -EBADF);
		failed = 1;
	}

	// Without /proc there is no second, read-only description of the memfd to be had
	fd = config_create(0, COMMAND_MASTER_ON);
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	rdonly = open(path, O_RDONLY);
	if (rdonly >= 0) {
		err = pci_config_bus_master_set(rdonly, 0, 0);
		if (err != -EBADF || config_check(fd, 0, COMMAND_MASTER_ON)) {
			printf("FAILED: Bus Master of a read-only fd; err(%d) expected(%d)\n", err,
			       -EBADF);
			failed = 1;
		}
		// Already as wanted: nothing is written, so nothing fails
		err = pci_config_bus_master_set(rdonly, 0, 1);
		if (err) {
			printf("FAILED: Bus Master already set, on a read-only fd; err(%d)\n",
			       err);
			failed = 1;
		}
		close(rdonly);
	}
	close(fd);

	err = pci_func_bus_master_set(NO_BDF, 0);
	if (err != -ENOENT) {
		printf("FAILED: Bus Master of a function that does not exist; err(%d) "
		       "expected(%d)\n",
		       err, -ENOENT);
		failed = 1;
	}
	err = pci_func_bus_master_set("", 0);
	if (err != -EINVAL) {
		printf("FAILED: Bus Master of an empty address; err(%d) expected(%d)\n", err,
		       -EINVAL);
		failed = 1;
	}

	if (!failed) {
		printf("PASSED: Bus Master of a configuration space that cannot be reached is an "
		       "error\n");
	}
	return failed;
}

/**
 * A heap over host memory, with the arithmetic translator: nothing in a case reads the addresses
 */
static void
heap_create(struct dmamem_heap *heap, struct dmamem *dmem)
{
	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;
	dmem->size = HEAP_NBYTES;
	dmem->base_iova = HEAP_NBYTES;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->base_va = mmap(NULL, HEAP_NBYTES, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	assert(dmem->base_va != MAP_FAILED);
	dmem->cpu_va = dmem->base_va;
	assert(!dmamem_heap_init(heap, dmem, 4096));
}

static void
heap_destroy(struct dmamem_heap *heap, struct dmamem *dmem)
{
	dmamem_heap_term(heap);
	munmap(dmem->base_va, HEAP_NBYTES);
}

/**
 * A controller on a device as uio leaves it, BAR0 being host memory and the configuration space
 * at offset 0 in config_fd
 */
static void
fake_ctrlr(struct nvme_controller *ctrlr, uint8_t *bar0, int config_fd)
{
	memset(ctrlr, 0, sizeof(*ctrlr));
	upcie_device_init(&ctrlr->dev);
	ctrlr->dev.backend = UPCIE_IPC_BACKEND_UIO;
	ctrlr->dev.config_fd = config_fd;
	ctrlr->dev.func.bars[0].region = bar0;
	ctrlr->dev.func.bars[0].size = bar0 ? 0x1000 : 0;
}

/// How a case gives the configuration space
enum config { CONFIG_WRITABLE, CONFIG_SEALED, CONFIG_NONE };

static int
config_for(enum config config, uint16_t command)
{
	int fd;

	if (config == CONFIG_NONE) {
		return -1;
	}
	fd = config_create(0, command);
	if (config == CONFIG_SEALED) {
		assert(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
	}
	return fd;
}

/**
 * Open a controller left enabled by a previous user, reporting the given CAP and CSTS, and compare
 * the result, the command register it leaves, whether the admin queue is still allocated, and
 * that the device is kept
 *
 * A controller that disables does not come ready, as CSTS does not change, so the open goes as
 * far as the enable.
 */
static int
open_expect(const char *what, uint64_t cap, uint32_t csts, enum config config, uint16_t command_in,
	    int expected, uint16_t command, int expect_kept)
{
	struct nvme_controller ctrlr;
	struct dmamem_heap heap;
	struct dmamem dmem;
	uint8_t *bar0 = bar0_map(cap, csts);
	int fd = config_for(config, command_in);
	size_t used;
	int failed;
	int err;

	nvme_mmio_cc_write(bar0, nvme_reg_cc_set_en(0, 0x1));
	heap_create(&heap, &dmem);
	fake_ctrlr(&ctrlr, bar0, fd);

	err = nvme_controller_open(&ctrlr, &heap);
	used = dmamem_heap_used(&heap);
	failed = err != expected || !used != !expect_kept || ctrlr.aq_alive ||
		 ctrlr.dev.config_fd != fd || ctrlr.dev.func.bars[0].region != bar0 ||
		 (fd >= 0 && config_check(fd, 0, command));
	heap_destroy(&heap, &dmem);
	munmap(bar0, 0x1000);
	if (fd >= 0) {
		close(fd);
	}

	if (failed) {
		printf("FAILED: open of %s; err(%d) expected(%d), command expected(0x%04" PRIx16
		       "), used(%zu) expect_kept(%d)\n",
		       what, err, expected, command, used, expect_kept);
		return 1;
	}

	printf("PASSED: open of %s; err(%d) used(%zu)\n", what, err, used);
	return 0;
}

static int
test_open(void)
{
	uint64_t cap = (uint64_t)CAP_TO << 24;
	int failed = 0;

	// A controller that stays enabled is not handed the bus
	failed += open_expect("a controller with CSTS.RDY stuck", cap, CSTS_RDY, CONFIG_WRITABLE,
			      COMMAND_MASTER_OFF, -ETIMEDOUT, COMMAND_MASTER_OFF, 0);
	failed += open_expect("a controller with CSTS.RDY and CSTS.CFS stuck", cap,
			      CSTS_RDY | CSTS_CFS, CONFIG_WRITABLE, COMMAND_MASTER_OFF, -EIO,
			      COMMAND_MASTER_OFF, 0);
	failed += open_expect("a removed controller", ~0ULL, ~0U, CONFIG_WRITABLE,
			      COMMAND_MASTER_OFF, -ENODEV, COMMAND_MASTER_OFF, 0);
	failed +=
		open_expect("a controller with CAP.MPSMIN=1", cap | (1ULL << CAP_MPSMIN), 0x0,
			    CONFIG_WRITABLE, COMMAND_MASTER_OFF, -ENOTSUP, COMMAND_MASTER_OFF, 0);

	// Bus Master is set after the reset, before the admin queue is taken
	failed += open_expect("a configuration space that cannot be reached", cap, 0x0,
			      CONFIG_NONE, 0, -EBADF, 0, 0);
	failed += open_expect("a configuration space that takes no write", cap, 0x0, CONFIG_SEALED,
			      COMMAND_MASTER_OFF, -EPERM, COMMAND_MASTER_OFF, 0);

	// The controller is left with CC.EN=1: cut off before the queue goes back to the heap,
	// also when Bus Master was set before the open
	failed += open_expect("a controller that does not come ready", cap, 0x0, CONFIG_WRITABLE,
			      COMMAND_MASTER_ON, -ETIMEDOUT, COMMAND_MASTER_OFF, 0);
	failed += open_expect("a controller that does not come ready, and Bus Master that does "
			      "not clear",
			      cap, 0x0, CONFIG_SEALED, COMMAND_MASTER_ON, -EBUSY,
			      COMMAND_MASTER_ON, 1);

	return failed;
}

/**
 * Close an enabled controller reporting the given CSTS, or a removed one when 'csts' is all ones,
 * and compare what the close returns, the command register, whether the admin queue is still
 * allocated, and that the device is kept
 *
 * Bus Master starts set. The admin queue comes from a heap over host memory unless 'with_aq' is
 * 0. With 'unmapped' the controller has no BAR0. A 'shutdown_ms' of 0 fails the shutdown notice.
 */
static int
close_expect(const char *what, uint32_t csts, enum config config, int with_aq, int unmapped,
	     uint32_t shutdown_ms, int expected, uint16_t command, int expect_kept)
{
	struct nvme_controller ctrlr;
	struct dmamem_heap heap;
	struct dmamem dmem;
	uint64_t sq_iova, cq_iova;
	uint8_t *bar0 = bar0_map((uint64_t)CAP_TO << 24, 0x0);
	int fd = config_for(config, COMMAND_MASTER_ON);
	size_t used;
	int failed;
	int err;

	heap_create(&heap, &dmem);
	fake_ctrlr(&ctrlr, unmapped ? NULL : bar0, fd);
	if (with_aq) {
		assert(!nvme_qpair_init(&ctrlr.aq, 0, 256, bar0, &heap, &ctrlr.aq_sq_offset,
					&ctrlr.aq_cq_offset, &ctrlr.aq_prp_offset, &sq_iova,
					&cq_iova));
		ctrlr.aq_alive = 1;
	}
	ctrlr.base.timeout_ms = WAIT_MS;
	ctrlr.shutdown_timeout_ms = shutdown_ms;
	if (csts == ~0U) {
		memset(bar0, 0xff, 0x1000);
	} else {
		nvme_mmio_cc_write(bar0, nvme_reg_cc_set_en(0, 0x1));
		mmio_write32(bar0, NVME_REG_CSTS, csts);
	}

	err = nvme_controller_close(&ctrlr, &heap);
	used = dmamem_heap_used(&heap);
	failed = err != expected || !used != !expect_kept || ctrlr.aq_alive ||
		 ctrlr.dev.config_fd != fd || ctrlr.dev.backend != UPCIE_IPC_BACKEND_UIO ||
		 (fd >= 0 && config_check(fd, 0, command));
	heap_destroy(&heap, &dmem);
	munmap(bar0, 0x1000);
	if (fd >= 0) {
		close(fd);
	}

	if (failed) {
		printf("FAILED: close of %s; err(%d) expected(%d), command expected(0x%04" PRIx16
		       "), used(%zu) expect_kept(%d)\n",
		       what, err, expected, command, used, expect_kept);
		return 1;
	}

	printf("PASSED: close of %s; err(%d) used(%zu)\n", what, err, used);
	return 0;
}

static int
test_close(void)
{
	// CSTS.SHST=complete so that the shutdown notice has nothing to wait for
	const uint32_t stuck = CSTS_RDY | CSTS_SHST_COMPLETE;
	const uint32_t failed_stuck = CSTS_RDY | CSTS_CFS;
	int failed = 0;

	failed += close_expect("a controller that disables", 0x0, CONFIG_WRITABLE, 1, 0, WAIT_MS,
			       0, COMMAND_MASTER_ON, 0);
	failed += close_expect("a controller with CSTS.RDY stuck", stuck, CONFIG_WRITABLE, 1, 0,
			       WAIT_MS, -ETIMEDOUT, COMMAND_MASTER_OFF, 0);
	failed += close_expect("a controller with CSTS.RDY stuck and Bus Master that does not "
			       "clear",
			       stuck, CONFIG_SEALED, 1, 0, WAIT_MS, -EBUSY, COMMAND_MASTER_ON, 1);
	failed += close_expect("a controller with CSTS.RDY and CSTS.CFS stuck, and no "
			       "configuration space",
			       failed_stuck, CONFIG_NONE, 1, 0, WAIT_MS, -EBUSY, 0, 1);
	// Nothing is kept, so the wait is what is reported
	failed += close_expect("a controller with CSTS.RDY stuck and no admin queue", stuck,
			       CONFIG_NONE, 0, 0, WAIT_MS, -ETIMEDOUT, 0, 0);
	// A removed controller does not DMA: released without a try at Bus Master
	failed += close_expect("a removed controller", ~0U, CONFIG_WRITABLE, 1, 0, WAIT_MS,
			       -ENODEV, COMMAND_MASTER_ON, 0);
	failed += close_expect("a controller without BAR0", stuck, CONFIG_WRITABLE, 1, 1, WAIT_MS,
			       0, COMMAND_MASTER_ON, 0);

	// The shutdown notice is reported when nothing after it fails
	failed += close_expect("a controller without a shutdown timeout", 0x0, CONFIG_WRITABLE, 1,
			       0, 0, -EINVAL, COMMAND_MASTER_ON, 0);
	return failed;
}

/**
 * The phases of an I/O queue pair's create and delete, on a controller that completes no admin
 * command: the heap phases submit nothing, and the admin phases take and give back nothing of
 * the heap
 *
 * BAR0 here reaches the doorbells, so the admin SQ tail doorbell counts what was submitted.
 */
static int
test_io_qpair_phases(void)
{
	struct nvme_controller ctrlr;
	struct dmamem_heap heap;
	struct dmamem dmem;
	struct nvme_qpair qp;
	size_t sq_offset, cq_offset, prp_offset, before, taken;
	uint64_t sq_iova, cq_iova;
	uint8_t *bar0 =
		mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int failed = 1, err;

	assert(bar0 != MAP_FAILED);
	*(volatile uint64_t *)bar0 = 0xff; // CAP.MQES: 256 entries
	heap_create(&heap, &dmem);
	fake_ctrlr(&ctrlr, bar0, -1);
	ctrlr.base.nsqa = 4;
	ctrlr.base.ncqa = 4;
	ctrlr.base.admin_timeout_ms = WAIT_MS;
	nvme_qid_bitmap_init(ctrlr.qids);
	assert(!nvme_qpair_init(&ctrlr.aq, 0, 256, bar0, &heap, &ctrlr.aq_sq_offset,
				&ctrlr.aq_cq_offset, &ctrlr.aq_prp_offset, &sq_iova, &cq_iova));
	ctrlr.aq_alive = 1;
	before = dmamem_heap_used(&heap);

	err = nvme_controller_io_qpair_alloc(&ctrlr, &qp, 32, &heap, &sq_offset, &cq_offset,
					     &prp_offset, &sq_iova, &cq_iova);
	taken = dmamem_heap_used(&heap);
	if (err || (qp.qid != 1) || (taken <= before) || mmio_read32(bar0, 0x1000)) {
		printf("FAILED: io_qpair_alloc_dmamem; err(%d) qid(%u) used(%zu)\n", err, qp.qid,
		       taken);
		goto out;
	}
	// The CQ's create times out, so the SQ's is not submitted
	err = nvme_controller_io_qpair_create_cmds(&ctrlr, &qp, sq_iova, cq_iova);
	if (!err || (dmamem_heap_used(&heap) != taken) || (mmio_read32(bar0, 0x1000) != 1)) {
		printf("FAILED: io_qpair_create_cmds; err(%d) used(%zu) submitted(%u)\n", err,
		       dmamem_heap_used(&heap), mmio_read32(bar0, 0x1000));
		goto out;
	}
	// Both deletes are submitted although the first times out
	err = nvme_controller_io_qpair_delete_cmds(&ctrlr, &qp);
	if (!err || (dmamem_heap_used(&heap) != taken) || (mmio_read32(bar0, 0x1000) != 3)) {
		printf("FAILED: io_qpair_delete_cmds; err(%d) used(%zu) submitted(%u)\n", err,
		       dmamem_heap_used(&heap), mmio_read32(bar0, 0x1000));
		goto out;
	}
	nvme_controller_io_qpair_free(&ctrlr, &qp, &heap, sq_offset, cq_offset, prp_offset);
	if ((dmamem_heap_used(&heap) != before) || (nvme_controller_qid_alloc(&ctrlr) != 1) ||
	    (mmio_read32(bar0, 0x1000) != 3)) {
		printf("FAILED: io_qpair_free_dmamem; used(%zu)\n", dmamem_heap_used(&heap));
		goto out;
	}
	printf("PASSED: the heap phases submit nothing, the admin phases use no heap\n");
	failed = 0;
out:
	nvme_qpair_term(&ctrlr.aq, &heap, ctrlr.aq_sq_offset, ctrlr.aq_cq_offset,
			ctrlr.aq_prp_offset);
	heap_destroy(&heap, &dmem);
	munmap(bar0, 0x2000);
	return failed;
}

int
main(void)
{
	int failed = 0;

	// An assert() aborts before buffered output reaches a pipe; keep the lines before it
	setvbuf(stdout, NULL, _IOLBF, 0);

	failed += reset_expect("a controller with CAP.MPSMIN=0", 0, 0x0, 0);
	failed += reset_expect("a controller with CAP.MPSMIN=1", 1, 0x0, -ENOTSUP);
	failed += reset_expect("a controller with CAP.MPSMIN=15", 15, 0x0, -ENOTSUP);
	// The wait comes first: a controller that does not disable is not reported as unsupported
	failed += reset_expect("a controller with CAP.MPSMIN=1 and CSTS.RDY stuck", 1, 0x1,
			       -ETIMEDOUT);
	failed += test_reset_removed();

	failed += test_wait_until_ready();
	failed += test_wait_until_not_ready();
	failed += test_wait_until_shutdown_complete();

	failed += test_bus_master(0);
	failed += test_bus_master(CONFIG_AT);
	failed += test_bus_master_errors();
	failed += test_open();
	failed += test_close();
	failed += test_io_qpair_phases();

	return failed ? 1 : 0;
}
