// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * How a controller is attached: driver probing, mode selection, vfio wiring
 *
 * Everything here answers "what is this BDF bound to, and how do we reach it",
 * keeping the runtime-environment and controller lifecycle in
 * xnvme_be_upcie_dev.c free of the sysfs and vfio detail.
 */
#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <dirent.h>
#include <limits.h>
#include <xnvme_dev.h>
#include <xnvme_be_upcie.h>

int
xnvme_be_upcie_get_driver_name(const char *bdf, char *driver_name, size_t driver_name_len)
{
	char path[PATH_MAX] = {0};
	char link[PATH_MAX] = {0};
	ssize_t nbytes;
	char *base;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver", bdf);

	nbytes = readlink(path, link, sizeof(link) - 1);
	if (nbytes < 0) {
		return -errno;
	}

	base = strrchr(link, '/');
	if (!base || !base[1]) {
		return -EINVAL;
	}

	snprintf(driver_name, driver_name_len, "%s", base + 1);

	return 0;
}

static int
xnvme_be_upcie_resolve_vfio_cdev(const char *bdf, char *cdev_path, size_t cdev_path_len)
{
	char sysfs_path[PATH_MAX] = {0};
	DIR *dir;
	struct dirent *ent;
	int found = 0;

	snprintf(sysfs_path, sizeof(sysfs_path), "/sys/bus/pci/devices/%s/vfio-dev", bdf);
	dir = opendir(sysfs_path);
	if (!dir) {
		return -errno;
	}
	while ((ent = readdir(dir))) {
		if (strncmp(ent->d_name, "vfio", 4) != 0) {
			continue;
		}
		snprintf(cdev_path, cdev_path_len, "/dev/vfio/devices/%s", ent->d_name);
		found = 1;
		break;
	}
	closedir(dir);
	return found ? 0 : -ENOENT;
}

/**
 * Return non-zero if the target BDF has a vfio-cdev entry
 */
static int
_bdf_has_vfio_cdev(const char *bdf)
{
	char cdev_path[PATH_MAX] = {0};

	return xnvme_be_upcie_resolve_vfio_cdev(bdf, cdev_path, sizeof(cdev_path)) == 0;
}

/**
 * Read the kernel driver bound to `bdf` and derive the attachment mode.
 *
 * vfio-pci        -> VFIO_CDEV if /dev/iommu and a vfio-cdev entry both
 *                    exist, otherwise VFIO_TYPE1 (legacy vfio container).
 *                    Env override: XNVME_UPCIE_VFIO_MODE = iommufd | type1.
 * uio_pci_generic -> UIO_LUT (pci_bar_map + hostmem hugepage + LUT).
 * anything else   -> -ENOTSUP.
 *
 * On VFIO_CDEV, `cdev_path` is filled with the device node to open.
 *
 * @return 0 on success, negative errno on error.
 */
int
xnvme_be_upcie_mode_from_driver(const char *bdf, const char *driver_name,
				enum xnvme_be_upcie_mode *mode, char *cdev_path,
				size_t cdev_path_len)
{
	int err;

	if (!strcmp(driver_name, "uio_pci_generic")) {
		*mode = XNVME_BE_UPCIE_MODE_UIO_LUT;
		return 0;
	}

	if (strcmp(driver_name, "vfio-pci")) {
		XNVME_DEBUG("FAILED: unsupported driver '%s'", driver_name);
		return -ENOTSUP;
	}

	{
		const char *override = getenv("XNVME_UPCIE_VFIO_MODE");

		if (override && !strcmp(override, "iommufd")) {
			*mode = XNVME_BE_UPCIE_MODE_VFIO_CDEV;
		} else if (override && !strcmp(override, "type1")) {
			*mode = XNVME_BE_UPCIE_MODE_VFIO_TYPE1;
		} else if (access("/dev/iommu", R_OK | W_OK) == 0 && _bdf_has_vfio_cdev(bdf)) {
			*mode = XNVME_BE_UPCIE_MODE_VFIO_CDEV;
		} else {
			*mode = XNVME_BE_UPCIE_MODE_VFIO_TYPE1;
		}
	}

	if (*mode != XNVME_BE_UPCIE_MODE_VFIO_CDEV) {
		return 0;
	}

	err = xnvme_be_upcie_resolve_vfio_cdev(bdf, cdev_path, cdev_path_len);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_resolve_vfio_cdev(%s); err(%d)", bdf, err);
		return err;
	}

	return 0;
}
#endif
