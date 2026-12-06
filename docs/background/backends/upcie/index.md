(sec-backends-upcie)=

# uPCIe

**xNVMe** provides kernel-bypassing backends implemented using **uPCIe**, a
minimal header-only **user space** NVMe driver. Unlike **SPDK**, **uPCIe** has
no reactor, threading model, or application framework — just direct PCIe BAR
access and DMA.

The backend config **{ref}`sec-backends-upcie-host`** allocates DMA buffers in
host memory, backed by hugepages. Memory of a GPU, or of any other device that
exports a dma-buf, is registered with `xnvme_buf_register_dmabuf()`, for PCIe
peer-to-peer (P2P) transfers directly between the NVMe device and that memory.

The backend also supports a **{ref}`sec-backends-upcie-cplane`** mode in which
several processes share a single NVMe controller via a designated server
process.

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

**upcie** supports `uio_pci_generic` (no-IOMMU path) and `vfio-pci`
(IOMMU-backed path).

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

```{toctree}
:maxdepth: 1
:hidden:

host
cplane
```
