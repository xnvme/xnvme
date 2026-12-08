(sec-backends-upcie-host)=

# uPCIe (host memory)

The **upcie** backend allocates I/O buffers from a DMA heap backed by
**hugepages** in host memory. Physical addresses are resolved via
`/proc/self/pagemap` and cached at allocation time, so no address translation
is needed on the I/O path.

(sec-backends-upcie-host-config)=

## System Configuration

### Hugepages

Reserve them with the `hugepages` tool, `pipx install hugepages`, and lift the
memlock limit; `xnvme env` reports both:

```bash
hugepages setup --count 128
ulimit -l unlimited
```

Each hugepage is 2 MiB by default. The number required depends on the total
DMA buffer space needed by the application.

### IOVA of the heap

With the controller on `vfio-pci`, through iommufd or type1, the heap is mapped
at an IOVA equal to its address, as is memory registered with
`xnvme_buf_register()`, so both translate alike. User addresses lie far above
the IOVAs a platform reserves low, listed in
`/sys/bus/pci/devices/<bdf>/iommu_group/reserved_regions`, but have to fit the
IOMMU's aperture, typically 48 bits, and stay clear of the device-memory window
(see `XNVME_UPCIE_IOVA_BASE`).

Where the heap does not fit there, as behind an IOMMU of 39 bits, it is mapped
at 4 GiB instead, and nothing can be registered. Setting
`XNVME_UPCIE_HOST_IOVA_BASE` maps it at the IOVA given, with the same
consequence. That suits a process that registers nothing, behind an IOMMU whose
page table grows deeper with the highest IOVA mapped, as an AMD IOMMU's does:

```bash
XNVME_UPCIE_HOST_IOVA_BASE=0x100000000  # 4 GiB
```

The heap then has to end below the device-memory window, and stay clear of the
reserved regions.

`uio_pci_generic` is unaffected, as its DMA addresses are physical.

(sec-backends-upcie-host-queue-external)=

## Queue pairs driven by another device

A GPU or another device can submit and reap the commands of an I/O queue pair
that the CPU created, with no code of its vendor in xNVMe.
`xnvme_queue_create()` with `external` set in `struct xnvme_queue_opts`
creates the pair at `sq` and `cq` in memory the caller registered with
`xnvme_buf_register()` or `xnvme_buf_register_dmabuf()`, for example VRAM
exported as a dma-buf, and allocates no queue memory of its own.
`xnvme_queue_get_info()` describes any queue in a `struct xnvme_queue_info`:
the interface it reaches the device through, its capacity and its options. On
upcie, the interface is `XNVME_QUEUE_IFACE_NVME_PCIE`, and for an external
queue the description holds everything the program that drives it needs. The
`nvme` part is laid out as uPCIe's `struct nvme_qpair_info`: the queue
identifier, the depth, the entry sizes, the phase tag of the first pass over
the completion queue, and the offsets of the two doorbells. `regs` holds the
controller's CAP, VS and CSTS as read at the call, so that the program learns
the queue size limit, the doorbell stride, the minimum page size, the version
and whether the controller is ready or has failed without a mapping of the
page of registers. `sq`, `cq` and
`doorbells` describe the queue memory and the page of doorbells in a `struct
xnvme_mem_info` each, laid out as uPCIe's `struct upcie_mem_info`: whether the
memory is host memory, device memory or registers, its address, its length,
and the dma-buf it can be imported from, so that a device can turn down a
queue it cannot reach. Queue memory in a dma-buf is described with the
dma-buf, and with the kind and owner that the caller gave in the `struct
xnvme_mem_info` it registered the dma-buf with through
`xnvme_buf_register_dmabuf()`. Other queue memory is `HOST`. The doorbells are
`MMIO` at this process's mapping of BAR0, which a program on the CPU writes,
with a dma-buf of the page that vfio-pci exports, which another device
imports; the CPU cannot map that dma-buf. xNVMe neither reads nor writes the
queues, and returns `-EPERM` for a command, a poke, a drain or a reap on such
a queue. The caller zeroes the completion queue before the call, and deletes
the queue with `xnvme_queue_delete()` once the other device has stopped. The
doorbell dma-buf comes from vfio-pci, so it is there only when the controller
is attached through a vfio-pci cdev on a kernel that exports a BAR as a
dma-buf; otherwise `dmabuf_fd` is -1. On a controller served by another
process, the client asks the server for the doorbell dma-buf, and the same
condition holds for how the server attached the controller.

`xnvme_aisio/xnvme_aisio.h` is the code that drives an external queue from the
other device. It compiles as C, C++, CUDA, HIP and OpenCL C without the rest
of libxnvme, and links to nothing. `xnvme_aisio_queue_check()` decides from
the description whether the device reaches the queue: its own memory, the
memory of another device whose dma-buf it imports, host memory its runtime
maps, and the doorbells through a mapping of its own or the doorbell dma-buf.
`xnvme_aisio_queue_init()` fills a `struct xnvme_aisio_queue` from the
description and the addresses at which the device reaches the queue memory and
the doorbells. Code on the device writes submission queue entries with
`xnvme_aisio_sq_write()`, rings the tail doorbell with
`xnvme_aisio_sq_ring()`, finds the completion of a command by its identifier
with `xnvme_aisio_cq_find()`, and rings the head doorbell with
`xnvme_aisio_cq_advance()`; `xnvme_aisio_io_group()` does all four for a group
of threads that each submit a command. `xnvme_aisio_mirror_copy()` is the loop
that keeps `cq_mirror` of a queue the CPU drives. What the header takes from
each compiler, the qualifiers, the fence before a doorbell, the clock and the
barrier of a group, is in `xnvme_aisio/xnvme_aisio_target.h`, where a caller
can replace it. On OpenCL C the fence is `mem_fence(CLK_GLOBAL_MEM_FENCE)`,
which the specification does not say orders a store to a queue before the
store to a doorbell across PCIe; that it does on a given device is unverified.

`xnvme_queue_create()` places a queue the CPU drives. The `sq` and `cq` of
`struct xnvme_queue_opts` name registered memory for the submission and
completion queue, and the CPU submits and reaps as on any queue. With
`cq_mirror` the other device gets a smaller part: the controller writes
completions to `cq`, such as VRAM beside the payloads, and the CPU reads them
from `cq_mirror`, a copy in host memory that the other device keeps. The other
device copies each entry in order once its phase tag says it is posted, and
writes the entry's last 4 bytes, which hold the phase tag, after its first 12.

`libxnvme-cuda`, built with `with-cuda` where `nvcc` is found, does both for
an NVIDIA GPU. `xnvme_cuda_queue_create()` creates an external queue in VRAM,
registered as the GPU's device memory, returns `-ENOTSUP` when
`xnvme_aisio_queue_check()` decides from the queue's description that the GPU
does not reach it, and otherwise gives a `struct xnvme_aisio_queue` for a
kernel to drive with the functions of `xnvme_aisio/xnvme_aisio.h`, for example
`xnvme_aisio_io_group()`. CUDA cannot import the doorbell dma-buf, so the
library maps BAR0 from sysfs, which takes `CAP_SYS_ADMIN`, and, where the
GPU's IOMMU domain translates, maps the doorbell page into that domain with
the `iommu_map_pa` module. `xnvme_cuda_mirror_create()` fills `cq` and
`cq_mirror` of `struct xnvme_queue_opts` and keeps the copy with a resident
kernel. The examples `xnvme example cuda-initiated` and `xnvme example
cuda-assisted` show the two.

(sec-backends-upcie-host-limitations)=

## Limitations

- **No `buf_realloc`.** Buffer reallocation is not implemented and returns
  `ENOSYS`.
- **Registering memory** (`xnvme_buf_register()` / `xnvme_buf_unregister()`):
  - Through an IOMMU (iommufd or type1), any memory aligned to the larger of the
    CPU's page and the IOMMU's smallest page, where the heap sits at its
    address (see above), and outside the device-memory window, which fails
    with `ERANGE`. The pages are pinned, and count against the locked-memory
    limit unless the process has `CAP_IPC_LOCK`. A client of a server registers
    only when it could map the server's heap at the server's address, and
    counts what it registers against its own locked-memory limit.
  - A client of a server maps at an IOVA equal to its address, in an address
    space shared with every other client, so `xnvme_buf_register()` fails with
    `EEXIST` where another client holds that range. Allocate the memory
    elsewhere and register it again. This is rare with a few clients
    registering a few GiB each, more common with large registrations or many
    clients, and certain for two copies of one program running with
    address-space randomisation off. A client unregisters what it still has
    registered as it closes; only one that dies first leaves mappings behind,
    which stay until the server stops.
  - To map at all, a client is given the server's iommufd or vfio container,
    with which it can also remove the server's heap, or another client's
    memory, from the device's reach. The clients of a server are one trust
    domain, as they already are through the heap and BAR0 they share.
  - With `uio_pci_generic`, only memory in hugetlb pages of the heap's hugepage
    size, aligned to it, since only those keep the physical address the device
    was given. Reading that address needs `CAP_SYS_ADMIN`. Memory mapped
    `MAP_PRIVATE` does not keep it across `fork()`: whichever of parent and
    child writes first is moved to a copy, and if that is the parent, the
    device goes on using the page the child now has. A process that forks
    while memory is registered should map it `MAP_SHARED`, or mark it
    `MADV_DONTFORK`.
  - A dma-buf is registered with `xnvme_buf_register_dmabuf()` and
    unregistered with `xnvme_buf_unregister()`. Host memory and a dma-buf
    registered at overlapping addresses fail with `EBUSY`.

  `xnvme_buf_get_alignment()` reports the alignment for the case at hand, and
  `ENOSYS` where registering is not possible.
- **Controller reset** and **subsystem reset** are not supported. These
  operations disable the controller and re-enable it, but do not re-program the
  admin submission/completion queues. Without full re-initialization the
  controller times out waiting for the first admin command after re-enable.
  Both pseudo commands return `ENOSYS`.
