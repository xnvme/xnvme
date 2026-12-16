.. SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
..
.. SPDX-License-Identifier: BSD-3-Clause

=============================
 xNVMe third-party directory
=============================

Take a look at ``.reuse/dep5`` as well and produce a SBOM via the
REUSE-software tool::

  reuse spdx

This file and directory contain information about the software on which xNVMe
depend. The licenses and links to project web-pages and sources are provided
and a brief summary of how xNVMe uses the third-party software.

REPOS/subprojects/spdk/
  Summary: For the xNVMe backend using SPDK, then this git submodule is
  provided and tagged with the SPDK version on which xNVMe has been tested.

  License: BSD-3-Clause
  https://github.com/spdk/spdk/blob/master/LICENSE

  Repos: https://github.com/spdk/spdk
  Website: https://spdk.io/

REPOS/subprojects/upcie/
  Summary: Header-only library for user-space PCIe and NVMe, used by the Linux
  platform code and the ``upcie`` backends. Retrieved by
  ``subprojects/upcie.wrap`` at the revision it names: a release tag, or
  the branch ``wip`` while xNVMe depends on unreleased uPCIe changes.

  License: BSD-3-Clause
  https://github.com/safl/upcie/blob/main/LICENSE

  Repos: https://github.com/safl/upcie

REPOS/subprojects/upcie-ipc/
  Summary: Header-only device server protocol on top of uPCIe, used by the
  ``upcie`` backend and by ``homi`` to serve and reach a controller across
  processes. Retrieved by ``subprojects/upcie-ipc.wrap`` at the revision
  it names: a release tag, or the branch ``main`` while xNVMe depends on
  unreleased upcie-ipc changes.

  License: BSD-3-Clause
  https://github.com/safl/upcie-ipc/blob/HEAD/LICENSE

  Repos: https://github.com/safl/upcie-ipc

REPOS/subprojects/ufuse/
  Summary: Header-only library for the FUSE and CUSE wire protocols, used by
  the character devices of ``homi`` and ``qublk``. Retrieved by
  ``subprojects/ufuse.wrap`` at the release tag it pins.

  License: BSD-3-Clause
  https://github.com/safl/ufuse/blob/main/LICENSE

  Repos: https://github.com/safl/ufuse

SYSTEM:freebsd:/
  Summary: Headers for the FreeBSD Kernel NVMe driver IOCTLs are used by the
  ``be/fbsd``, then headers for backend. These headers are not distributed with
  xNVMe but rather expected to be available on the system where xNVMe is built.

  License: BSD-3-Clause

  Repos: https://svnweb.freebsd.org/
  Website: https://www.freebsd.org/

SYSTEM::linux:/
  Summary: Headers for the Linux Kernel NVMe driver IOCTLs are used by the
  ``be/linux`` backend. These headers are not distributed with xNVMe but rather
  expected to be available on the system where xNVMe is built.

  License: GPL-2.0 WITH Linux-syscall-note
  https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/include/uapi/linux/nvme_ioctl.h?h=v5.3-rc8

  Repos: https://github.com/spdk/spdk
  Website: https://www.linuxfoundation.org/
