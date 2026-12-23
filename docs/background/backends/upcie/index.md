(sec-backends-upcie)=

# uPCIe

**xNVMe** provides kernel-bypassing backends implemented using **uPCIe**, a
minimal header-only **user space** NVMe driver. Unlike **SPDK**, **uPCIe** has
no reactor, threading model, or application framework — just direct PCIe BAR
access and DMA.

Three backend configs are available, differing in where I/O buffers are
allocated:

- **{ref}`sec-backends-upcie-host`** — DMA buffers in host memory, backed by
  hugepages.
- **{ref}`sec-backends-upcie-cuda`** — DMA buffers in GPU device memory,
  enabling PCIe peer-to-peer (P2P) transfers directly between the NVMe device
  and the GPU.
- **{ref}`sec-backends-upcie-hip`**: the same for AMD GPU device memory,
  through HIP.

Additionally, the host-memory backend supports a
**{ref}`sec-backends-upcie-cplane`** mode in which several processes share a
single NVMe controller via a designated server process.

(sec-backends-upcie-identifiers)=

## Device Identifiers

When using **user space** NVMe drivers, the operating-system kernel NVMe
driver is detached and the device is bound either to `uio_pci_generic` for the
legacy no-IOMMU path or to `vfio-pci` for the IOMMU-backed path. Thus, the
device files in `/dev/`, such as `/dev/nvme0n1`, are not available. Devices
are instead identified by their PCI id (`0000:03:00.0`), and namespace
identifier via the `--nsid` option.

(sec-backends-upcie-config)=

## System Configuration

### Driver Attachment

Move a controller off the kernel NVMe driver and onto vfio-pci, or
uio_pci_generic on a host without an IOMMU, with `xnvme driver --be upcie`; see
which controllers there are, and the driver each is on, with `xnvme list`:

```bash
xnvme list
xnvme driver --be upcie 0000:03:00.0
```

It binds only the named controller, and refuses one whose namespaces are
mounted, held, used as swap or open.
`xnvme driver --be io_uring 0000:03:00.0` returns it to the kernel driver. It reserves no hugepages; the `hugepages`
tool does, `hugepages setup --count 1024`, and `iommu show` prints the mode the
kernel runs the IOMMU in; `pipx install hugepages iommu` installs both, and
`xnvme env` says whether anything is missing.

**upcie**, **upcie-cuda** and **upcie-hip** all support `uio_pci_generic`
(no-IOMMU path) and `vfio-pci` (IOMMU-backed path). For the GPU backends see
{ref}`sec-backends-upcie-cuda-iommu`.

(sec-backends-upcie-attachment)=

### Attachment Modes

The attachment mode follows the driver bound to the device, and decides how
DMA memory is wired up:

`uio_pci_generic`
: UIO_LUT. BAR mapping plus a hugepage-backed lookup-table translator.

`vfio-pci` with `/dev/iommu`
: VFIO_CDEV. One iommufd IOAS shared across controllers, memory imported
  from a hugepage-backed memfd.

`vfio-pci` without `/dev/iommu`
: VFIO_TYPE1. The legacy vfio container, one per runtime, with the
  hugepage mapped into it.

Between the two `vfio-pci` modes, the backend prefers VFIO_CDEV when
`/dev/iommu` is available and the device has a `vfio-dev` entry, falling
back to VFIO_TYPE1. Setting `XNVME_UPCIE_VFIO_MODE` to `iommufd` or
`type1` forces the choice.

### Privileges

**uPCIe** requires root for two reasons:

1. Reading `/proc/self/pagemap` to translate virtual to physical addresses
   for DMA.
2. Accessing VFIO device nodes and writing PCI config space via sysfs to
   enable Bus Master when needed.

(sec-backends-upcie-dual)=

## Dual-Backend Operation

The same PCIe device can be opened simultaneously with both **upcie** and
**upcie-cuda**. This lets one handle send I/O through host-memory buffers while
another sends I/O through GPU device-memory buffers, both going to the same NVMe
controller. Opening order does not matter; the controller is torn down only when
the last handle across both backends is closed. Attempting to open the same URI
with an unrelated backend while either uPCIe backend holds it returns `-EBUSY`.

The memory of the process outlives the handles of one backend. The host heap
is released when the last uPCIe controller of the process is closed, whichever
backend opened it, and so is the GPU runtime of **upcie-cuda** or **upcie-hip**
once an open of a GPU device has brought it up, even an open that then failed.
The GPU runtime is the CUDA context the backend retained or found current, or
the HIP device it set, the device heap, and the completion queues of
`XNVME_QUEUE_P2P_CQ_MIRROR`. While an **upcie** handle stays open, closing the
last **upcie-cuda** handle releases none of it, and a GPU device opened again in
that time gets the runtime as it is, with the `device_heap_size` of the first
open; the size given to the later open does not take effect. A later open with
a `gpu_id` other than the one the runtime is on fails with `-EINVAL`. A CUDA
context the backend found current is the application's, so the application
keeps it until that last close.

Under `uio_pci_generic`, a controller whose open or close returns `-EBUSY` did
not stop and its Bus Master could not be cleared, so it may still write into
memory of the process. The host heap and the device heap are then kept until
the process exits, and nothing new is taken from them: every open in the
process fails with `-EBUSY`, also one of a controller that is already open, and
so does every new allocation of a buffer or a queue, with `xnvme_buf_alloc()`
returning `NULL` and `errno` set to `EBUSY`. Handles already open keep doing
I/O with the buffers and queues they already have, and freeing those and
closing the handles works as before. What such a handle has not read before
then, its identify data and its geometry, it cannot read any more, as the
buffer to read them into is a new allocation: `xnvme_dev_get_geo()`,
`xnvme_dev_get_ns()` and the like return them filled with zeros. A server
process of the control plane in this state refuses the buffers and queues its
clients ask for the same way.
Memory the application registered with `xnvme_buf_register()` is its own and is
not kept; xNVMe cannot hold it back from being freed.

Before opening both handles, complete the system configuration for each backend:
hugepages for {ref}`sec-backends-upcie-host` and the additional CUDA and kernel
requirements for {ref}`sec-backends-upcie-cuda`.

### Example

```c
struct xnvme_opts host_opts = {0};
struct xnvme_opts cuda_opts = {0};

xnvme_opts_set_defaults(&host_opts);
xnvme_opts_set_defaults(&cuda_opts);
host_opts.be = "upcie";
cuda_opts.be = "upcie-cuda";

struct xnvme_dev *host_dev = xnvme_dev_open("0000:03:00.0", &host_opts);
struct xnvme_dev *cuda_dev = xnvme_dev_open("0000:03:00.0", &cuda_opts);
```

```{toctree}
:maxdepth: 1
:hidden:

host
cuda
hip
cplane
```
