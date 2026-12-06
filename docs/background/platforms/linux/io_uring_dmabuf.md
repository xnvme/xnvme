(sec-platforms-linux-async-io_uring_dmabuf)=

# Async. I/O on GPU memory via `io_uring_dmabuf`

```{warning}
This needs a kernel that is not yet released. See
{ref}`sec-platforms-linux-async-io_uring_dmabuf-kernel`.
```

The `io_uring_dmabuf` backend lets `io_uring` read and write GPU memory on a
regular NVMe block device. A CUDA or HIP allocation is exported as a `dma-buf`
and registered with `io_uring` as a fixed buffer. The NVMe controller then
transfers directly to and from the GPU over PCIe peer-to-peer.

Unlike {ref}`sec-backends-upcie-cuda`, this uses the kernel NVMe driver, so the
device is e.g. `/dev/nvme0n1`.

## Usage

Select the backend with `opts.be` or `--be`:

```bash
xnvme perf-storage run /dev/nvme0n1 --be io_uring_dmabuf --direct \
    --iopattern randread --iosize 4096 --qdepth 32 --runtime 10 --cpumask 0x1
```

Register GPU memory with `xnvme_buf_register()` and release it with
`xnvme_buf_unregister()`.
Buffers from `xnvme_buf_alloc()` are in host memory, IO on them is regular
`io_uring` IO.

```c
cudaMalloc(&buf, nbytes);
xnvme_buf_register(dev, buf, nbytes);
```

`xnvme_buf_register()` registers the allocation with the ring of every queue
of the device, and a new queue registers the allocations already registered.
IO on a registered buffer is submitted as `IORING_OP_READ_FIXED` /
`IORING_OP_WRITE_FIXED`. The allocation is exported whole, as the CUDA or HIP
allocation holding the range, and registered in whole pages, with the form of
`IORING_REGISTER_BUFFERS_UPDATE` that takes a dma-buf, which the series under
{ref}`sec-platforms-linux-async-io_uring_dmabuf-kernel` adds. Registering host
memory records its range, so that a `dma-buf` registered over that range
returns `-EBUSY`, as does host memory registered over a `dma-buf`. See
{ref}`sec-background-memory` for what registering does on the other backends.

A `dma-buf` from another exporter, such as `udmabuf` or a DMA heap, is
registered with `xnvme_buf_register_dmabuf()`, described by the address the
caller chooses for its first byte, its size and the memory it holds.
`xnvme_cmd_pass()` on a queue translates a payload address in the registered
range to the buffer index and offset of the `dma-buf`.

```c
struct xnvme_mem_info mem = {
	.kind = XNVME_MEM_KIND_HOST, // a udmabuf; XNVME_MEM_KIND_DEVICE for a GPU's
	.va = (uintptr_t)buf,
	.nbytes = nbytes, // the size of the whole dma-buf
	.dmabuf_fd = fd,
};

xnvme_buf_register_dmabuf(dev, &mem);
```

## Limitations

| | |
|---|---|
| Target | A raw NVMe block device opened with `O_DIRECT`, `opts.direct`, which the open checks |
| Polling | Not supported, `IORING_SETUP_IOPOLL` fails queue initialization |
| Other commands | `xnvme_cmd_pass_iov()`, synchronous and admin commands return `-EINVAL` for a payload in a registered `dma-buf` |
| Size | A `dma-buf` of at most 1 TiB, the kernel's limit for a registered buffer |
| Count | At most 256 mapped allocations per device |
| Threads | `xnvme_buf_register()`, `xnvme_buf_register_dmabuf()` and `xnvme_buf_unregister()` must not run while IO is in flight on the device |

(sec-platforms-linux-async-io_uring_dmabuf-kernel)=

## Kernel

The `io_uring` and `nvme-pci` support is applied to the `io_uring` tree, but
not yet in a released kernel:

- [rw-dmabuf-v11](https://lore.kernel.org/all/cover.1791975048.git.asml.silence@gmail.com/)
- [rw-dmabuf](https://github.com/isilence/linux/commits/rw-dmabuf-v11/)

The backend is built with `liburing` and CUDA or HIP. No `liburing` release
has the UAPI of the series yet, so xNVMe defines the part it uses itself. On a
kernel without the series, opening the device fails with `-ENOTSUP`. The
[systems-devenv](https://github.com/refenv/systems-devenv) guest runs a kernel
with the series, and the CI runs the backend there, on an emulated AMD GPU.

(sec-platforms-linux-async-io_uring_dmabuf-iommu)=

## IOMMU

When an IOMMU translates for the NVMe device, the exporter of the `dma-buf`
maps the GPU memory into the IOMMU domain of the device as the kernel NVMe
driver attaches to it. No other kernel module is needed.

`amdgpu` does this, and so does the NVIDIA open kernel module from 610.43.02.
Tested with 620.70.10.
