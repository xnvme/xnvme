// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * xnvme_opts.dmabuf_map as the upcie backend parses it
 * ====================================================
 *
 * map_pa is accepted only in a build with the UAPI headers of the dmabuf_import and iommu_map_pa
 * modules, which uPCIe reports as UPCIE_HAVE_DMABUF_IMPORT and UPCIE_HAVE_IOMMU_MAP_PA; without
 * them it is -ENOTSUP, where the module paths would be stubs failing every mapping. auto and
 * map_file are accepted either way, and map_file and map_pa need a controller behind an iommufd.
 *
 * No device is needed.
 */
#include <xnvme_be_upcie.h>

static int
parse(enum xnvme_be_upcie_mode mode, const char *name, enum xnvme_be_upcie_dmabuf_map *map)
{
	struct xnvme_opts opts = {0};

	snprintf(opts.dmabuf_map, sizeof(opts.dmabuf_map), "%s", name);

	return xnvme_be_upcie_dmabuf_map_from_opts(mode, &opts, map);
}

static int
expect(enum xnvme_be_upcie_mode mode, const char *name, int err_expected,
       enum xnvme_be_upcie_dmabuf_map map_expected)
{
	enum xnvme_be_upcie_dmabuf_map map = XNVME_BE_UPCIE_DMABUF_MAP_AUTO;
	int err = parse(mode, name, &map);

	if ((err != err_expected) || (!err && (map != map_expected))) {
		fprintf(stderr,
			"FAILED: mode(%d) dmabuf_map(%s): err(%d) map(%d); expected err(%d) "
			"map(%d)\n",
			mode, name, err, map, err_expected, map_expected);
		return 1;
	}

	return 0;
}

int
main(void)
{
	const int have_pa = UPCIE_HAVE_DMABUF_IMPORT && UPCIE_HAVE_IOMMU_MAP_PA;
	enum xnvme_be_upcie_mode cdev = XNVME_BE_UPCIE_MODE_VFIO_CDEV;
	int failed = 0;

	printf("UPCIE_HAVE_DMABUF_IMPORT(%d) UPCIE_HAVE_IOMMU_MAP_PA(%d)\n",
	       UPCIE_HAVE_DMABUF_IMPORT, UPCIE_HAVE_IOMMU_MAP_PA);

	failed += expect(cdev, "", 0, XNVME_BE_UPCIE_DMABUF_MAP_AUTO);
	failed += expect(cdev, "auto", 0, XNVME_BE_UPCIE_DMABUF_MAP_AUTO);
	failed += expect(cdev, "map_file", 0, XNVME_BE_UPCIE_DMABUF_MAP_FILE);
	failed += expect(cdev, "map_pa", have_pa ? 0 : -ENOTSUP, XNVME_BE_UPCIE_DMABUF_MAP_PA);
	failed += expect(cdev, "map_none", -EINVAL, 0);
	failed += expect(XNVME_BE_UPCIE_MODE_UIO_LUT, "map_file", -EINVAL, 0);
	failed +=
		expect(XNVME_BE_UPCIE_MODE_VFIO_TYPE1, "auto", 0, XNVME_BE_UPCIE_DMABUF_MAP_AUTO);

	return failed ? 1 : 0;
}
