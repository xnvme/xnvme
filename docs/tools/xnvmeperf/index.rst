.. _sec-tools-xnvmeperf:

xnvme perf-storage, perf-buf, perf-xfer and perf-mediate
########################################################

**xnvme perf-storage** is a multi-threaded async I/O benchmark for NVMe
devices. It runs a time-bounded async I/O loop and reports per-device and
aggregate IOPS and throughput. A ``verify`` subcommand checks data integrity by
writing a known per-LBA pattern and reading it back.

**xnvme perf-xfer** measures transfers between memories, without NVMe devices:
``htod`` gives the host-to-device copy bandwidth of a GPU, the ceiling of the
bounce path described below.

**xnvme perf-buf** measures what preparing memory for a device costs:
``register`` times registering a dma-buf or host memory with a device,
``heap`` times opening a device with a host heap of a given size,
``lookup`` times looking up the device address of registered memory, and
``alloc`` times allocating buffers for I/O and freeing them.

**xnvme perf-mediate** measures what it costs a server to mediate a client's
NVMe reads, against clients that submit to queue pairs of their own. It
drives controllers on vfio-pci with the NVMe driver of the ``upcie`` backend,
and is built on x86_64 with that backend.

Two subcommands of **xnvme perf-storage**, ``cuda-run`` and ``cuda-verify``,
need a build with CUDA support (``XNVME_BE_UPCIE_CUDA_ENABLED``); without it
they are listed but return ``-ENOSYS``. They run NVMe I/O directly from CUDA
kernels via the :ref:`sec-backends-upcie-cuda` backend, bypassing the host I/O
path entirely.

Two more, ``hip-run`` and ``hip-verify``, need a build with HIP support
(``XNVME_BE_UPCIE_HIP_ENABLED``) and do the same from HIP kernels via the
:ref:`sec-backends-upcie-hip` backend.

``xnvme perf-xfer htod``, ``--buf-host-bounce`` and the GPU buffers of
``run`` on ``io_uring_dmabuf`` need a build with CUDA or HIP
(``XNVME_CUDA_ENABLED`` or ``XNVME_HIP_ENABLED``); without one they return
``-ENOSYS``. ``--gpu-id`` selects the GPU.

.. literalinclude:: xnvmeperf_usage.out
   :language: bash

.. literalinclude:: xnvmeperf_xfer_usage.out
   :language: bash

.. literalinclude:: xnvmeperf_buf_usage.out
   :language: bash

.. literalinclude:: xnvmeperf_mediate_usage.out
   :language: bash

``run`` — Benchmark
===================

Runs async I/O against one or more NVMe devices for a fixed duration. Devices
are listed as trailing positional arguments. One thread is spawned per CPU in
``--cpumask``, e.g. ``0x3`` spawns two threads on CPUs 0 and 1. If there are
more devices than CPUs, devices are split evenly so each thread owns a slice and
runs one async job per owned device. If there are more CPUs than devices,
devices are assigned round-robin so multiple threads drive the same device
concurrently.

.. literalinclude:: xnvmeperf_run_usage.out
   :language: bash

The title of the results block carries the library version and the revision
the library was built from, so a measurement can be traced back to the exact
commit. The revision is what ``git describe --tags --dirty=+ --always``
reported at build time; a trailing ``+`` means the tree had uncommitted
changes. A source archive made with ``meson dist``, such as the
``xnvme-0.7.5.tar.gz`` CI builds from, carries the revision it was cut from.
A copy of the sources with neither git metadata nor that stamp shows
``unknown`` in its place.

After the results, a ``NUMA locality`` table gives one row per job: the CPU
the job's thread runs on and that CPU's NUMA node, the device and the NUMA
node of its PCIe function, and the NUMA node and smallest page size of the
job's payload, as ``xnvme_buf_get_props()`` reports them. A node or page size
that is not known prints as ``-``, for example for a payload in GPU memory or
in a dma-buf, or for a device that is not a PCIe function of this host. A job whose CPU or payload lies on another
node than its device is counted in a warning below the table, since its I/O
crosses the interconnect between the nodes.

Example — sequential read on a single device::

   xnvme perf-storage run --iopattern read --qdepth 32 --iosize 4096 \
       --runtime 10 --cpumask 0x1 /dev/nvme0n1

Example — random write across two devices on two CPUs::

   xnvme perf-storage run --iopattern randwrite --qdepth 64 --iosize 4096 \
       --runtime 10 --cpumask 0x3 /dev/nvme0n1 /dev/nvme1n1

With ``--be upcie-cuda`` or ``--be upcie-hip`` the payloads land in GPU memory
while the CPU drives the queues. Adding ``--p2p-cq-mirror`` places the completion
queues there as well, so the controller's completion writes no longer queue
behind its data writes; see :ref:`sec-backends-upcie-cuda-p2p-cq-mirror` for when
that matters. Example::

   xnvme perf-storage run --iopattern randread --qdepth 128 --iosize 512 \
       --runtime 10 --cpulist 0 --be upcie-cuda --p2p-cq-mirror 0000:01:00.0

For ``cuda-run``, ``cuda-verify``, ``hip-run`` and ``hip-verify``, where the
GPU issues the I/O, the queue pair lives in GPU memory. Adding
``--sq-hostmem`` moves the submission queue into host memory, which the
controller fetches from faster than from GPU memory; see
:ref:`sec-backends-upcie-cuda-gpu` for the trade-off.

``--buf-host-bounce`` keeps the I/O on a host backend and moves each payload
on to the GPU named by ``--gpu-id`` once it completes, with the runtime's
asynchronous copy. Every queue slot has a host buffer of its own, page-locked
so the copy runs at link speed, and a slot is reused only once its copy has
drained, so when the copy is slower than the drive, submission waits for it.
At most 128 MiB of such buffers are in flight per device, so that the heap
stays within the GPU's IOMMU aperture; the host heap is sized with headroom
for the per-buffer overhead and for the hugepages a served **homi** shares,
and kept under the 4 GiB at which the DMA mapping collides in that aperture,
which is what caps the usable ``--iosize``. A buffer the runtime refuses to
page-lock is copied at the pageable rate, which the report then shows.
Example::

   xnvme perf-storage run --iopattern randread --qdepth 64 --iosize 4096 \
       --runtime 10 --be upcie --buf-host-bounce --gpu-id 0 0000:01:00.0

``--completion`` selects how a job takes its completed I/Os from the queue:
``cb``, the default, has ``xnvme_queue_poke()`` call the callback assigned to
the queue for each, and ``reap`` retrieves them with ``xnvme_queue_reap()``
into an array of ``--qdepth`` pointers and accounts for them in a loop. The
I/O submitted is the same. The callback returns each command context to the
queue with ``xnvme_queue_put_cmd_ctx()``, and the submission takes one back
with ``xnvme_queue_get_cmd_ctx()``. With ``reap``, ``run`` submits the next
I/O on the command context it has just reaped and makes neither call, except
with ``--buf-host-bounce``. The two therefore differ by what the completion
path of the library costs and by those two calls per I/O. A job reaps again
when ``xnvme_queue_reap()`` returns ``-EINTR``, ``-EAGAIN`` or ``-EBUSY``; for
any other error it stops using its queue, and the command exits non-zero.
``verify`` takes the option as well. Example::

   xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 \
       --runtime 10 --cpumask 0x1 --completion reap /dev/nvme0n1

``xnvme perf-xfer htod`` measures what that copy delivers on its own: it keeps
``--qdepth`` page-locked copies of ``--iosize`` in flight to the GPU for
``--runtime`` seconds and reports the host-to-device GB/s, taking no
devices::

   xnvme perf-xfer htod --iosize 4096 --qdepth 64 --runtime 10 --gpu-id 0

``--dmabuf-fd`` puts the payloads in a dma-buf that the process inherited as
that descriptor, from any exporter: a GPU's memory exported by a program that
allocates it, a vfio-pci BAR, or host memory through ``/dev/udmabuf``. Each
job registers the dma-buf with its device using
``xnvme_buf_register_dmabuf()``, named by addresses reserved with
``PROT_NONE`` and described as ``--dmabuf-kind`` and ``--dmabuf-owner`` say,
and takes a slice of it as its payload, ``--iosize`` rounded up to whole
pages. When there are more jobs than slices, jobs share slices. Neither the
library nor the CPU accesses the memory, so ``run`` does not fill it first.
The dma-buf must be whole pages and at least one slice. ``--dmabuf-kind`` is
required with ``--dmabuf-fd``: ``host`` for host memory, such as a udmabuf, or
``device`` for the memory of a device, with ``--dmabuf-owner`` its PCI
address, for example ``0000:81:00.0`` for a GPU.
``xnvme_buf_register_dmabuf()`` returns ``-EINVAL`` for a kind that is not the
exporter's, where it knows the exporter: udmabuf exports host memory and
vfio-pci a device's. On the upcie interface, a dma-buf that iommufd's
``IOMMU_IOAS_MAP_FILE`` returns an error for, such as a udmabuf, needs the
``dmabuf_import`` and ``iommu_map_pa`` modules. The program that exports the
dma-buf starts the run, for example with the dma-buf as descriptor 3::

   xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 \
       --runtime 10 --cpumask 0x1 --be upcie --dmabuf-fd 3 --dmabuf-kind device \
       --dmabuf-owner 0000:81:00.0 0000:01:00.0

``xnvme perf-buf register`` times the registration that such a run does
before its first I/O: it registers the dma-buf of ``--dmabuf-fd`` with the
device and unregisters it, once and then ``--count`` times. It prints, as YAML,
the microseconds of the first registration and unregistering, and the minimum,
median and maximum of each call over the ``--count`` after them, so that a
cost of the first call alone is not in those. It registers the whole dma-buf,
so the exporter decides the size. With ``--homi-id`` the registrations go
through the server::

   xnvme perf-buf register 0000:01:00.0 --be upcie --dmabuf-fd 3 --dmabuf-kind host \
       --count 100

Without ``--dmabuf-fd``, ``register`` times ``xnvme_buf_register()`` of host
memory of each size of ``--mib``, sizes in MiB separated by commas. The memory
is of base pages, or of the hugetlb pages of ``--huge``, ``2M`` or ``1G``,
which must be reserved. Each size is timed twice: ``faulted`` is memory written
before the first registration, so that its pages are faulted in, and
``untouched`` is memory mapped afresh for each registration and never written.
upcie on ``uio_pci_generic`` registers only whole hugetlb pages of its heap's
page size, see :ref:`sec-backends-upcie-host-limitations`. For example::

   xnvme perf-buf register 0000:01:00.0 --be libvfn --mib 2,64,1024 --huge 2M --count 20

``xnvme perf-buf heap`` times opening the device and closing it, with a host
heap of each size of ``--mib``. The upcie backends allocate the heap of
hugetlb pages, lock it and map it for the device as they open it.
``XNVME_UPCIE_VFIO_MODE``, ``iommufd`` or ``type1``, chooses how they map it,
and the YAML records it::

   XNVME_UPCIE_VFIO_MODE=type1 xnvme perf-buf heap 0000:01:00.0 --be upcie --mib 64,1024 --count 10

``xnvme perf-buf lookup`` times ``xnvme_buf_vtophys()``, which looks up the
device address of an address in memory, as upcie, libvfn and SPDK do for each
payload when they build a command. It looks up an address in each page of a
buffer of 2 MiB from ``xnvme_buf_alloc()``, then in each page of registered
memory: the dma-buf of ``--dmabuf-fd``, or host memory of each size of
``--mib``, of the pages of ``--huge``. It prints, as YAML, the nanoseconds of
the first lookup, and the minimum, median and maximum per lookup over
``--count`` batches of 1024 lookups. ``xnvme_buf_vtophys()`` takes the lock of
the control plane, which a command does not, so the times include taking and
releasing that lock. Backends that translate no addresses, such as the Linux
kernel's, return ``-ENOSYS``::

   xnvme perf-buf lookup 0000:01:00.0 --be upcie --mib 2,1024 --huge 2M --count 100

``xnvme perf-buf alloc`` times ``xnvme_buf_alloc()`` and ``xnvme_buf_free()``.
It allocates a buffer of ``--iosize`` bytes, 4096 by default, and ``--count``
more, holding them all, then frees them in the order they were allocated. It
prints, as YAML, the microseconds of the first allocation and free, and the
minimum, median and maximum of each call over the ``--count`` after them::

   xnvme perf-buf alloc 0000:01:00.0 --be upcie --count 2000

``register`` of host memory, ``lookup`` and ``alloc`` take ``--cpulist``: a
thread pinned to each CPU it lists does the same as the one thread without it,
on the same device, and the threads start together. The YAML gives
``nthreads``, the minimum, median and maximum over the calls of every thread
together, and the slowest first call of the threads::

   xnvme perf-buf alloc 0000:01:00.0 --be upcie --count 2000 --cpulist 2-9

``verify`` — Data integrity check
==================================

Writes ``--count`` sequential I/Os with a per-LBA stamp pattern, then reads
them back and compares against the expected data. Reports the number of
mismatches and I/O errors per device, and exits non-zero when either is not
zero. On a namespace whose metadata is kept apart from the data, the metadata
is written and compared too, unless the backend takes no metadata buffer.

.. literalinclude:: xnvmeperf_verify_usage.out
   :language: bash

Example::

   xnvme perf-storage verify --iosize 4096 --count 256 /dev/nvme0n1

``cuda-run`` — GPU benchmark
============================

.. seealso::

   :ref:`sec-backends-upcie-cuda`
      Backend setup, system configuration, and memory architecture.

   :ref:`sec-backends-upcie-cuda-gpu-domain`
      Required with an IOMMU enabled. Without it the run succeeds while every
      I/O fails.

   :ref:`sec-api-c-gpu`
      The ``libxnvme_cuda`` API used to create queues and dispatch commands
      from CUDA kernels.

Requires the ``upcie-cuda`` backend. All queues across all devices are driven
by a single CUDA kernel: each CUDA block owns one NVMe queue and each thread
within the block owns one queue slot. The grid has ``ndevs × --nqueues``
blocks in total.

The slots of a queue form groups of one warp, 32 slots, that take turns: a
group reaps the queue's next batch of completions and refills the room they
leave, while the other groups' commands stay in service. Submitting the whole
depth and then waiting for it would leave the queue empty for one GPU round
trip per depth's worth of I/O, so a single queue per drive could not reach the
drive's rate however deep it is. A depth below 32 is a single group.

A slot's previous command may still be in flight when a group reuses it,
since a group reaps the queue's oldest completions and not necessarily its
own, so a command identifier advances by the depth on every submission.
Each thread fences its own entry before the group's barrier: with two
batches in flight, a single fence by the thread that rings the doorbell let
the controller fetch entries before they were written and execute what it
found there, a few per million.
The stop flag lives in host memory, where reading it is a PCIe round trip
on the turn's critical path, so the kernel samples it every 32nd turn, and
it rings the doorbell without a second fence, since every entry was fenced
before the barrier.

Both ``--qdepth`` and ``--iosize`` must be powers of 2. Supported patterns are
``read``, ``write``, ``randread``, and ``randwrite``.

.. literalinclude:: xnvmeperf_cuda_run_usage.out
   :language: bash

Example — sequential read, four queues of depth 32 on two devices::

   xnvme perf-storage cuda-run --iopattern read --nqueues 4 --qdepth 32 --iosize 4096 \
       --runtime 10 --be upcie-cuda 0000:01:00.0 0000:02:00.0

Example — random write, single queue::

   xnvme perf-storage cuda-run --iopattern randwrite --qdepth 64 --iosize 4096 \
       --runtime 10 --be upcie-cuda 0000:01:00.0

``cuda-verify`` — GPU data integrity check
==========================================

Uses the same queue topology as ``cuda-run``. For each queue slot the kernel
writes a unique LBA-stamped pattern, then reads it back on the host and
compares against the expected data. This is intended to confirm that
``cuda-run`` results reflect correct I/O rather than silent data corruption.

.. literalinclude:: xnvmeperf_cuda_verify_usage.out
   :language: bash

Example::

   xnvme perf-storage cuda-verify --iosize 4096 --qdepth 32 --be upcie-cuda 0000:01:00.0

``hip-run`` and ``hip-verify``
==============================

.. seealso::

   :ref:`sec-backends-upcie-hip-gpu`
      The queues these create, their limits, and what the GPU driver must
      support.

``hip-run`` and ``hip-verify`` are the counterparts of ``cuda-run`` and
``cuda-verify``, and require the ``upcie-hip`` backend. A HIP block drives
each queue, with a thread per queue slot, so ``--qdepth`` is at most the
number of threads a block can have. Both take ``--sq-hostmem``, and
``--homi-id`` to run as clients of a HOMI server. As a client of a HOMI
server, ``--qdepth`` is at most 32, or 128 with ``--sq-hostmem``, since each
queue in GPU memory must fit a GPU page of 4 KiB.

.. literalinclude:: xnvmeperf_hip_run_usage.out
   :language: bash

.. literalinclude:: xnvmeperf_hip_verify_usage.out
   :language: bash

Example::

   xnvme perf-storage hip-run --iopattern randread --nqueues 2 --qdepth 32 --iosize 4096 \
       --runtime 10 --be upcie-hip --sq-hostmem 0000:01:00.0

``perf-mediate`` — Mediated NVMe reads
======================================

``direct`` and ``mediate`` read at random LBAs of namespace 1 of each
controller in the URI, a comma-separated list of up to four PCI addresses of
controllers on vfio-pci, which ``perf-mediate`` opens into one IOAS of one
iommufd. In ``direct`` mode, each client thread submits to an I/O queue pair
of its own. In ``mediate`` mode, each client thread places its reads as
requests in a ring, naming the buffer by a region, an offset and a length,
and one server thread checks each request against the client's grant, writes
the submission entry on the client's queue pair and returns the completion
through the client's completion ring. The checks are those a HOMI server that
mediates I/O applies: the opcode, the namespace, the LBA range, the length
against the LBA count and MDTS, and the region's bounds and generation.

A client thread runs on each CPU of ``--cpulist``; in ``mediate`` mode, the
first CPU runs the server and the others the clients. The YAML gives the
IOPS, the nanoseconds per I/O of the clients in ``direct`` mode and of the
server in ``mediate`` mode, the server's busy share, the completions per
polling pass and the doorbell writes per I/O. ``--pace-ns`` makes the server,
or each client in ``direct`` mode, wait after a polling pass that did work, so
that completions collect into larger batches. Four clients mediated by a
server on CPU 4, with 512-byte reads on two controllers::

   xnvme perf-mediate mediate 0000:01:00.0,0000:02:00.0 --cpulist 4,2,6,8,10 --iosize 512 --qdepth 256

``format`` formats namespace 1 of each controller with its current LBA format
and protection information and no secure erase, so that reads find
deallocated LBAs. Everything on the namespaces is lost.

``cijoe/tasks/bench_mediate.yaml`` runs a matrix of these measurements, which
``cijoe/configs/bench-mediate.toml`` sets, and summarises the repetitions of
each entry in ``artifacts/bench_mediate.md``.
