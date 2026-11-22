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
region of 256 KiB in a pool of 16 MiB that the GPU does not cache, which
limits the queue to 16384 entries. The pool is one buffer object, since the
controller's writes to a buffer object registered after another one did not
reach the GPU. A process that drives the controllers itself maps the pool
once; a client of a HOMI server registers it with the server once for each
controller. The pool is allocated with the first such queue and freed when
the last device closes, rather than with each queue, since freeing device
memory waits for the device and the resident kernel never lets it idle. The
slot table the host and the kernel share is the one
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

## Queues the GPU drives

`libxnvme_hip.h` is the HIP counterpart of the API that
{ref}`sec-api-c-gpu` describes: `xnvme_hip_queue_create()` creates an NVMe
queue pair that a HIP kernel drives with `xnvme_hip_cmd_io()`, and
`xnvme_hip_queue_destroy()` deletes it. `examples/xnvme_hip.hip` shows the
host setup and the kernel.

The queue pairs of a process lie in one pool of 16 MiB of uncached device
memory, allocated with the first queue. The GPU caches the memory that
`hipMalloc()` returns, and a kernel polling a completion queue there does not
see what the controller writes. The pool is one buffer object, since the
controller's writes to a buffer object registered after another one did not
show at the addresses the GPU uses. A process that drives the controllers
itself maps the pool once; a client of a HOMI server registers it with the
server once for each controller. Each queue pair takes a region of 256 KiB, so
a process has at most 64 of them, each at most 2047 entries deep. For a client
of a HOMI server, each queue in device memory must fit a GPU page of 4 KiB,
which limits the depth to 63, or to 255 with `XNVME_QUEUE_SQ_HOSTMEM`. A queue
whose delete fails keeps its region until its controller is closed; for a
client of a HOMI server, whose server keeps the queue until the client
disconnects, until the last `upcie-hip` device of the process is closed.

Passing `XNVME_QUEUE_SQ_HOSTMEM` places the submission queue in host memory,
taken from the process's heap or, on a served controller, from the server's,
and registered with HIP; the trade-off is the one
{ref}`sec-backends-upcie-cuda-gpu` describes. The completion queue stays in
the pool.

The kernel writes the doorbells itself, through the doorbell page of BAR0,
which `xnvme_hip_queue_create()` registers with `hipHostRegister()` and
`hipHostRegisterIoMemory`. The amdgpu driver in Linux 7.0 refuses the
registration and the amdgpu-dkms driver that ROCm ships accepts it; where it
is refused, `xnvme_hip_queue_create()` returns `-ENOTSUP`. A process holds
such queues or queues with `XNVME_QUEUE_P2P_CQ_MIRROR`, not both at once, as
for **upcie-cuda**.

`xnvme perf-storage hip-run` and `hip-verify` of {ref}`sec-tools-xnvmeperf` create
these queues, take `--sq-hostmem`, and take `--homi-id` to run as clients of
a HOMI server.
