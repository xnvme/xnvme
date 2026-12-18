(sec-backends-upcie-hip)=

# uPCIe HIP

The **upcie-hip** backend is the AMD counterpart of
{ref}`sec-backends-upcie-cuda`. I/O buffers come from a heap of **HIP device
memory**, so the NVMe device transfers to and from the GPU peer-to-peer.

(sec-backends-upcie-hip-p2p-cq-mirror)=

## Completions in device memory

**upcie-hip** implements `XNVME_QUEUE_P2P_CQ_MIRROR` the way
{ref}`sec-backends-upcie-cuda-p2p-cq-mirror` describes it for **upcie-cuda**,
with a wavefront per queue. Its kernel is the only device code in the library
and is compiled by `hipcc` in a translation unit of its own, together with
the one function that launches it; the build links that object like any
other, and the rest of **upcie-hip** is C against the HIP runtime.

The completion queue of such a queue is not carved from the heap: the GPU
caches the heap, and the controller writes behind those caches. It is a
region of its own that the GPU does not cache, 2 MiB and aligned to that,
since the dma-buf export it is registered through wants a range of that
size. It is kept for the next queue of the process rather than freed, since
freeing device memory waits for the device and the resident kernel never
lets it idle. The slot table the host and the kernel share is the one
{ref}`sec-backends-upcie-cuda-p2p-cq-mirror` describes.

(sec-backends-upcie-hip-memory-register)=

## Registering memory

`xnvme_buf_register()` works as {ref}`sec-backends-upcie-cuda-memory-register`
describes for **upcie-cuda**, with HIP device memory. Which controllers reach a
registration is as {ref}`sec-backends-upcie-cuda-iommu-register` describes:
every one where the process drives them itself, and those it was registered
through where they are served.

For served controllers: ROCm exports the whole buffer object a range lies in,
and allocations below 2 MiB share one buffer object. The registrations in one
object are handled together. A controller reaches all of them once one of them
is registered through that controller, and closing a controller drops them only
when no other controller reaches the object.

(sec-backends-upcie-hip-gpu)=

## GPU-Resident Queue API

**upcie-hip** supports GPU-resident NVMe queue pairs through
`libxnvme_hip.h`, as {ref}`sec-backends-upcie-cuda-gpu` describes for
**upcie-cuda**: `xnvme_hip_queue_create()` gives a queue pair in device memory
whose pointer a HIP kernel takes as an argument, and `xnvme_hip_cmd_io()`
submits a command per thread of a block and reaps it. The example
`xnvme example hip` shows both, and `xnvme perf-storage hip-run` and `hip-verify`
measure and verify I/O on such queues.

The queues are not carved from the heap, since the GPU caches the heap and the
controller reads and writes the queues behind those caches. A queue pair takes
a region of the pool that {ref}`sec-backends-upcie-hip-p2p-cq-mirror`
describes, which the GPU does not cache: the submission queue at its start,
the completion queue at its middle, and the queue's state at its end. The pool
holds 64 regions, shared with the completion queues of
`XNVME_QUEUE_P2P_CQ_MIRROR`, and a queue holds at most 16383 commands. On a
controller served by a homi server, the completion queue, and a submission
queue in device memory, must fit in one device page. With
`XNVME_QUEUE_SQ_HOSTMEM` the submission queue lies in host memory instead.

The GPU writes the doorbells itself, peer to peer, through the controller's
BAR0 registered with HIP as memory-mapped I/O: the mapping xNVMe has of BAR0,
or one of BAR0 in sysfs, which takes `CAP_SYS_ADMIN`. The first GPU-resident
queue of a controller registers them. Behind a translating IOMMU, BAR0 is
mapped into the GPU's domain with the `iommu_map_pa` module, as
{ref}`sec-backends-upcie-cuda-gpu-domain` describes, and
`XNVME_UPCIE_HIP_DOORBELL_SHARE` stands for `XNVME_UPCIE_CUDA_DOORBELL_SHARE`.

`hipHostRegister()` with `hipHostRegisterIoMemory` fails for a BAR under the
amdgpu driver of the Linux kernel, which does not pin the pages of a mapping of
memory-mapped I/O, and `xnvme_hip_queue_create()` then returns `-ENOTSUP`. The
amdgpu driver that ROCm ships as the `amdgpu-dkms` package registers it: its KFD
makes a buffer object at the physical address of such a mapping, so the GPU
writes the doorbells itself there.
With `XNVME_QUEUE_DOORBELL_RELAY` in its options, the GPU writes the doorbell
values to host memory instead, and a host thread copies each new value to the
doorbell. The thread runs for as long as such a queue exists and polls, so it
keeps a CPU core busy; the commands and completions still pass only between
the GPU and the controller. The option selects the relay also where HIP
registers the BAR, since a registered BAR does not mean that the GPU's stores
reach the controller: an emulated GPU can drop them. The example tries the
GPU's own doorbells first unless given `--relay`, and prints which of the two
it used, from whether a thread named `xnvme-hip-relay` runs. `xnvme perf
hip-run` and `hip-verify` take `--doorbell-relay`.

`xnvme_hip_cmd_io()` waits for a completion for the controller's timeout, which
it measures with `wall_clock64()`. A GPU that reports no wall clock rate, as an
emulated one can, waits without a timeout.

`xnvme_hip_cmd_io()` finds the completion of a thread's command by its command
identifier among the entries of the batch, since the controller need not
complete the commands in the order they were submitted.
