.. _sec-ci:

####
 CI
####

An overview of the environments and the virtual, and physical resources
utilized for the **xNVMe** **CI** is illustrated below.

.. figure:: ../../_static/xnvme-ci-overview.png
   :alt: **xNVMe** CI Resource Overview
   :align: center

   **xNVMe** **CI** environments and resources

The above figure is outdated, as **bench** and **verify** have been migrated
to a MaaS provider and are no longer on-premises. However, one system remains
on-prem because no MaaS provider currently offers a suitable replacement.

.. _sec-ci-infrastructure:

Infrastructure
##############

The main logical infrastructure component for the **xNVMe** **CI** is `GitHub
Actions`_ (**GHA**). **GHA** handles **events** occuring on the following
repositories:

* https://github.com/xnvme/xnvme/
* https://github.com/xnvme/xnvme.github.io
* https://github.com/xnvme/dpdk-windows-drivers

And decides what to execute and where. In other words **GHA** is utilized as a
**resource-scheduler** and **pipeline-engine**. The **executor** role is
delegated to `CIJOE`_ for details, then have a look at `CIJOE in xNVMe`_.

The motivation for this separation is to make it simpler to reproduce build,
test, and verfication issues occuring during a **CI** run, using locally
available resources, by executing the `CIJOE in xNVMe`_ tasks and scripts.

.. _sec-ci-jobs:

Jobs
####

The jobs performed by the **xNVMe** **CI** catch the following issues during
integration of changes / contributions:

* Code format issues

  - Linting and code-formating
  - clang-format for C
  - clippy for Rust
  - black / ruff for Python

* Build issues

  - Build with debug enabled and disabled
  - Detect linking issues with both the static and shared library
  - Tested on every OS listed in the :ref:`sec-toolchain` section
  
* Functional regressions

  - Running logical tests exercising all code-paths
  - Using a naive "ramdisk" backend
  - Using emulated NVMe devices via qemu
  - Using physical machines

In addition to cathing issues, then the CI is also utilized for:

* Benchmarking of **xNVMe**

  - Using physical machines
  - Measure peak IOPS for a single physical CPU core
  - Specifically for the integration of **xNVMe** in SPDK (``bdev_xnvme``)

* Statically Analyze the C code-base

  - CodeQL via GitHub
  - Coverity

* Produce and deploy documentation

  - Run all example commands (``.cmd`` files) and collect their output in
    ``.out`` files
  - Render the Sphinx-doc documentation as **HTML**
  - Upload rendered documentation to `xnvme.io via GitHub-pages`_

These following sections provide system-setup notes and other details for the
various **CI** jobs.

.. _sec-ci-when:

When the jobs run, and what is published
########################################

The ``verify`` workflow runs on pull-requests, and otherwise weekly for the
benchmarks, when started by hand, and for the documentation, which
``publish-docs`` and ``publish-release`` start. What a pull-request needs to
merge runs there once: a fixed set of jobs on every run,
and behind a ``gate:`` label, read when the run starts, the jobs in QEMU
guests, on lab machines, the benchmarks and the documentation with its
commands run (see :ref:`sec-contributing-labels`). The check ``ci-result``
says whether what ran passed. Main and its tags run none of it again but the
documentation. A newer run of a pull-request cancels the one in
progress, as does a newer run of a branch started the same way, by the
schedule or by hand for the same ``job``.

Each kind of job has a workflow file of its own, ``build.yml``,
``verify-emulated.yml`` for NVMe/PCIe and NVMe/TCP,
``verify-nvme-rdma-emulated.yml``, ``verify-gpu-emulated.yml``,
``verify-nvme-pcie-hardware.yml``, ``verify-makefile.yml``,
``verify-packaging.yml``, ``perf.yml`` and ``docgen-full.yml``.
``verify`` calls them, so they run as part of its run and use its artifacts,
and its ``ci-result`` checks every one that ran.

A push to main runs two workflows instead. ``publish-docs`` starts a
``docgen`` run of ``verify`` on main, which builds the documentation of main's
tree and deploys it to `xnvme.io via GitHub-pages`_. When the head commit is
``ver: bump to vX.Y.Z``, ``publish-release`` finds the pull-request that was
merged and the ``verify`` run the pull-request started on its head, in which
``ci-result`` and every gated job passed. It tags main ``vX.Y.Z`` and creates
the release, with the source archives, the Python sdist and the test results
of that run, and the ``CHANGELOG.rst`` section of the version as its notes,
and deploys the documentation that the run's ``docgen-full`` built as that of
the tag.
The artifacts are used only when the pull-request's head has the tree main
now has, which branch protection ensures by requiring it to be up to
date with main; otherwise the release fails. ``publish-release`` uploads
nothing to PyPI or crates.io; a maintainer does that after the release, see
:ref:`sec-contributing-release`.

Any job can be run by hand: start the ``verify`` workflow from the Actions tab,
on a branch, with ``job`` set to ``all`` for every job, or to ``verify``,
``perf`` or ``docgen``. A manual ``docgen`` run deploys the
documentation of its branch.

.. _sec-ci-sources:

Where the devices come from, and which guest runs what
######################################################

A verification job gets its NVMe devices from one of three sources:

* **emulated**: **QEMU** and the vfio-user device servers in `systems-devenv`_'s
  host container, on a GitHub-hosted runner, with the guest booted on a rig
* **passthru**: a lab machine's real drive, passed by vfio-pci to a guest
  booted in the same host container, on the lab machine
* **physical**: the machine's own OS, with no guest (the macOS machine)

The guest follows what is verified. Debian 13 is kept upstream-pure, a stock
kernel and in-tree drivers only, and verifies the transports on a kernel users
run.
The systems-devenv Ubuntu 26.10 guest carries a patched kernel and the drivers
built for it, matched to the device servers in the host container of the same
release, and verifies what needs them; a driver and a server from different
releases present as a wedged device rather than an error.

.. list-table:: What runs where
   :header-rows: 1
   :widths: 22 30 26 22

   * - Verifies
     - Emulated
     - Passthru
     - Physical
   * - NVMe/PCIe
     - ``verify-nvme-pcie-emulated``: Debian 13 with the IOMMU on and off, FreeBSD 14; rig
       ``storage-node-emulated``
     - ``verify-nvme-pcie-hardware / passthru``: Debian 13 on the lab machine; rig
       ``storage-node-passthru``
     - ``verify-nvme-pcie-hardware / physical``: macOS 14, through MacVFN
   * - NVMe/TCP
     - ``verify-nvme-tcp-emulated``: Debian 13, the kernel and SPDK initiators
     - none
     - none
   * - NVMe/RDMA
     - ``verify-nvme-rdma-emulated``: the systems-devenv Ubuntu 26.10 guest; rig
       ``rdma-node-emulated``
     - none
     - none
   * - NVMe with buffers in GPU memory
     - ``verify-gpu-emulated``: the systems-devenv Ubuntu 26.10 guest; rig
       ``compute-node-emulated``
     - none
     - none

A cell that says none has no job: that subject is not verified from that
source.

The benchmarks run on the passthru machines, weekly, on request, and on a
pull-request labelled ``gate:perf``, where ``ci-result`` counts them.

.. _sec-ci-environments:

Containers and guest images
###########################

The emulated **CI** jobs and ``docgen-full`` run inside a Docker host container
(set by **GHA**'s ``container:`` directive), and boot a **QEMU** guest as part
of their work. The host container comes from `systems-devenv`_, which adds the
vfio-user device servers to a `nosi`_ base; the guest images come from
`nosi`_ itself.
Both publish **OCI** artifacts on **GHCR**.

* **Host containers** carry the toolchain the **GHA** job itself uses: **QEMU**
  binaries, **CIJOE**, devbind / hugepages helpers, and ``vfu_kvssd``. They
  also carry the rigs a guest boots with, its PCIe topology and NVMe
  controllers, and the scripts that boot them. The **QEMU** jobs boot
  ``storage-node-emulated``; ``make guest-start RIG=<rig> ...`` takes others,
  rig names or files, each layered over the one before.

* **Guest disk images** are the qcow2 boot disk the in-job **QEMU** instance
  runs. They are pulled in-job by the ``stage_nosi_guest`` **CIJOE** script
  (invoked from ``guest.yaml`` right before ``guest_initialize``), which
  talks directly to the
  **OCI** Distribution API via stdlib ``urllib`` (no ``oras`` CLI dependency);
  the blob digest is pinned as ``oras.url`` under
  ``[system-imaging.images.<name>]`` in ``cijoe/configs/system_imaging.toml``.
  The nosi guests ship with root locked and an operator account ``odus``;
  ``cijoe/scripts/root_unlock.py`` runs right after ``guest_start`` to open
  root **SSH** so the rest of the **CIJOE** task continues as root unchanged
  (Linux uses ``chpasswd`` + ``systemctl``, FreeBSD uses ``pw usermod`` +
  ``service sshd reload``).

* **Distro-deps containers** are an image per Linux distribution with
  xNVMe's dependencies, as its ``toolbox/pkgs`` script installs them, for the
  build jobs and the source and binding jobs to run in, and for anyone to try a
  distribution in. The ``distro-deps`` workflow builds them from
  ``toolbox/pkgs/Dockerfile`` as
  ``ghcr.io/xnvme/xnvme/distro-deps-<os>-<ver>:main``: on a pull-request
  changing the scripts without pushing, and on ``main``, when a script changes
  and every 12 hours, pushing them.

.. list-table:: Per-job container + guest-image inventory
   :header-rows: 1
   :widths: 28 32 32

   * - Job
     - Host container
     - Guest disk image
   * - ``verify-nvme-pcie-emulated / (debian, trixie-iommu_enabled, ...)``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/nosi/debian-13-headless``
   * - ``verify-nvme-pcie-emulated / (debian, trixie-iommu_disabled, ...)``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/nosi/debian-13-headless``
   * - ``verify-nvme-pcie-emulated / (ubuntu, 2610-iommu39, ...)``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/systems-devenv/guest-ubuntu-2610``
   * - ``verify-nvme-pcie-emulated / (freebsd, 14, ...)``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/nosi/freebsd-14-headless``
   * - ``verify-nvme-tcp-emulated / (debian, trixie-iommu_enabled, ...)``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/nosi/debian-13-headless``
   * - ``verify-nvme-rdma-emulated``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE, rocm-ernic server)
     - ``refenv/systems-devenv/guest-ubuntu-2610``
   * - ``verify-gpu-emulated``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE, rocjitsu server)
     - ``refenv/systems-devenv/guest-ubuntu-2610``
   * - ``verify-nvme-pcie-hardware / passthru (debian, trixie-iommu_enabled, ...)``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE), on the MAAS runner
     - ``refenv/nosi/debian-13-headless``
   * - ``perf / bdev_xnvme``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE), on the MAAS runner
     - ``refenv/nosi/debian-13-headless``
   * - ``perf / latency (linux, ...)``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE), on the MAAS runner
     - ``refenv/nosi/debian-13-headless``
   * - ``perf / latency (freebsd, ...)``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE), on the MAAS runner
     - ``refenv/nosi/freebsd-14-headless``
   * - ``perf / latency (windows, ...)``
     - ``refenv/systems-devenv/host`` (QEMU, CIJOE, swtpm), on the MAAS runner
     - Windows 11, from the Hetzner Storage Box, on the runner
   * - ``docgen-full``
     - ``refenv/systems-devenv/host`` (upstream QEMU + CIJOE + vfu_kvssd)
     - ``refenv/nosi/debian-13-headless``

The emulated jobs and ``docgen-full`` run in the `systems-devenv`_ host container, with
upstream **QEMU**; the NVMe KV command set is supplied by `vfio-user-kvssd`_
over **vfio-user**, installed in the container. ``verify-nvme-pcie-hardware / passthru`` and the
benchmarks run the container on the lab machine, and pass its drive through
with ``PASSTHRU=0000:02:00.0``; they mount the machine's
``/home/ghr/system_imaging``, so a guest image is staged once per machine, and
the Windows image, which cannot be distributed, is there.

.. _sec-ci-devenv:

Reproducing a job, and developing in it
#######################################

The emulated jobs run the same make targets you run locally, in the same host
container; :ref:`sec-tutorials-devs-linux-reproduce-ci` describes them.

.. toctree::
   :maxdepth: 2
   :hidden:
   :includehidden:

   runners/hetzner-setup/index.rst
   runners/onpremise/index.rst
   misc/index.rst

.. _CIJOE in xNVMe: https://github.com/xnvme/xnvme/tree/main/cijoe
.. _CIJOE: https://cijoe.readthedocs.io
.. _GitHub Actions: https://github.com/features/actions
.. _nosi: https://github.com/refenv/nosi
.. _systems-devenv: https://github.com/refenv/systems-devenv
.. _vfio-user-kvssd: https://github.com/safl/vfio-user-kvssd
.. _xnvme.io via GitHub-pages: https://github.com/xnvme/xnvme.github.io
