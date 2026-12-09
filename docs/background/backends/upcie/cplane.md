(sec-backends-upcie-cplane)=
# uPCIe (control plane)

The **upcie** backend offers a **control plane** through which several
independent processes share NVMe controllers. One process **owns** a
controller: it opened the device, allocated the DMA memory, and holds the
admin queue. Any number of **clients** connect to what it owns and drive
their own I/O without re-initializing anything.

Ownership is not something a library user falls into. The server is
{ref}`sec-tools-homi`, which exists to be one. A process that names no server
runs on its own, and one that names a server nobody runs fails to open with
`ENOENT` rather than falling back.

```bash
# The server holds the controller for as long as it runs
xnvme homi serve --homi-id 1 --be upcie 0000:03:00.0

# Clients name the same id and connect to it
xnvme info 0000:03:00.0 --be upcie --homi-id 1
```

The identifier is `--homi-id`: the number a server listens under and a client
asks for. **homi**, **xnvme perf-storage** and **xnvme perf-buf register**
take that spelling and no other. Tools that are not about sharing still accept
`--shm_id`, which named this before there was a control plane, and it goes on
meaning a segment identifier for {ref}`sec-backends-spdk`, which hands the
value to DPDK. Either spelling sets both, so a value given once reaches
whichever backend reads it.

(sec-backends-upcie-cplane-model)=
## Process model

### Rendezvous

A server listens on a unix socket named for the identifier clients pass,
`/tmp/xnvme-homi-<homi_id>-upcie.sock`, and speaks uPCIe's device server
protocol, `upcie_ipc`, on it. A client derives the same name from
`--homi-id` and connects; finding nothing there means nobody is serving that
identifier, and the open fails with `ENOENT` rather than falling back to a
runtime of its own, so a process that asked to be served never silently runs
direct. Only the server opens controllers without the identifier and serves
them under it afterwards.

One socket for the whole runtime, whatever it holds, and one connection per
client process. Every request names the controller it is about, so a client
using several needs no more than the one connection, and nothing about what a
server holds has to be encoded in a file name.

The server answers version negotiation, attachment, region information, heap
allocations, DMA mappings and status, and the commands of uPCIe's NVMe domain:
the controller's base, admin commands and I/O queue pairs. A region export of
BAR0 gives a dma-buf of the doorbells, from `SQ0TDBL` to the end of the page
holding the last allocated queue's, for a program that drives its queues from
a device other than the CPU. A connection starts with `UPCIE_IPC_OP_VERSION`,
and a client refuses a server of another major version. Clients and servers of
different xNVMe releases are not expected to work together.

A socket rather than a shared segment because a segment cannot carry a file
descriptor, and under `vfio-pci` a descriptor is the only thing that grants
access to a device. It is a filesystem path rather than an abstract name
because an abstract address cannot be reached from another network namespace,
which a containerised client would need.

### A process without a server

A process that names no server opens each controller as its owner and serves
it to itself: the same server **homi** runs, inside the process, without a
socket and without threads of its own. The process then reaches the
controller through the requests of a client, as a client of **homi** does, so
the two paths are one. A request completes on the thread that makes it.

An admin command holds every other request of the process until it
completes, so a Format NVM holds up buffer allocation for as long as the
format takes.

**homi** opens its controllers with `xnvme_opts.homi_owner` set, which uses
them directly, as the owner, without serving them to itself. The owner sends
admin commands and commands on the sync queue pair, which the CUSE sessions of
**homi** use. Creating a queue and registering memory return `-ENOTSUP` for
the owner, since every other process reaches its controllers through a
server.

### What crosses when a client attaches a controller

Descriptors, and offsets into what they describe:

- the DMA heap, which the client maps to see the same memory;
- BAR0, so that the client rings its own doorbells;
- the controller's **base**, what the server opened it with: its capabilities,
  configuration and timeouts, which the client builds its own controller
  around, together with the offset of a description of the heap.

The heap description carries the physical address of each granule. The server
read those when it allocated, which needs `CAP_SYS_ADMIN`; leaving them where
the client will map them anyway is what lets an unprivileged client
translate at all.

### What a client does for itself, and what it asks for

A client submits I/O on queues it was allocated, ringing its own doorbell.
Nothing is on the socket during I/O.

Everything else is a request, because the resources belong to the server:

- **Queues.** Creating one means an admin command and memory from the heap, so
  the client asks and receives an identifier plus the offsets of its
  submission queue, completion queue and PRP scratch.
- **Memory.** The heap's allocator is the server's and its free list has no
  lock, so the client asks for chunks of the heap, of 2 MiB or of a larger
  buffer's size, and `xnvme_buf_alloc()` suballocates buffers from them
  without a request. The server counts a chunk, not a buffer, against its
  limit of regions per client. A chunk goes back to the server when its last
  buffer is freed, unless it is a chunk of 2 MiB and the client's only chunk.
- **Admin commands.** There is one admin queue and it belongs to the server.
  The payload does not travel with the request: the command names an address
  the device can already reach, so an identify lands in the client's own
  buffer and only the command and its completion cross.
  A command the controller refuses has completed, and its status reaches
  the client as it would reach the owning process; only a command that
  never completed is reported as an error. The server returns `-EPERM` for
  the commands that create or delete I/O queues, for Doorbell Buffer Config
  and for Asynchronous Event Request. A command that does not complete
  within `NVME_ADMIN_TIMEOUT_MS` marks the controller failed for every
  client, since a late completion would answer the next command; see
  **Removal and failure**.
- **Asynchronous events.** The server enables the SMART / Health critical
  warnings and the notices the controller reports in OAES, and keeps an
  Asynchronous Event Request of its own in flight. When it completes, the
  server reads the log page the event names, so the controller reports
  that type of event again, submits the request again, and sends the event
  with the log page to every client attached to the controller, as
  `NVME_IPC_OP_ASYNC_EVENT`. It reads the log page for Error Information,
  SMART / Health Information, Firmware Slot Information and the Changed
  Namespace List; for any other page, the client reads the page itself
  with an admin command. The notice carries only the bytes of the page
  that the server read, and a client that agreed to messages shorter than
  the notice gets the event without the page. A controller's thread takes
  an event while it runs a client's command, and polls the admin queue
  every 100 ms while it has none. A client of libxnvme takes the events with
  `xnvme_dev_event_get()`, and waits for them on the descriptor of
  `xnvme_dev_event_fd()`. Each controller queues 16 events in the client;
  an asynchronous event arriving at a full queue is dropped, and a removal,
  failure or reset is returned once the queue is empty.
- **Removal and failure.** When the device is unbound from vfio-pci, the
  kernel asks the server for it with the request interrupt, and the unbind
  waits until the server closes it. The server shuts the controller down,
  stops taking requests that name the controller, sends
  `UPCIE_IPC_DEVICE_EVENT_REMOVED` to the clients attached to it, and closes
  the device. It frees the queue pairs of clients that are gone, and those
  of an attached client when the client detaches or disconnects, since the
  client may write to them until it takes the event. The server marks
  a controller failed, and sends `UPCIE_IPC_DEVICE_EVENT_FAILED`, when an
  admin command does not complete, when vfio-pci reports an error, and when
  CSTS reports Controller Fatal Status or reads as all ones while the
  controller's thread polls. A client recovers a failed controller with
  `UPCIE_IPC_OP_DEVICE_RESET`: the server resets the controller, sets it up
  again, and sends each attached client `NVME_IPC_OP_CTRLR_RESET`; the
  client's queue pairs are then gone from the controller, and
  `NVME_IPC_OP_QPAIR_FREE` frees their memory without a delete command. A
  client of libxnvme takes these events as `XNVME_DEV_EVENT_REMOVED`,
  `XNVME_DEV_EVENT_FAILED` and `XNVME_DEV_EVENT_RESET`. On a removal or a
  reset, libxnvme returns `-ENXIO` for a command on a queue the controller
  no longer has, and completes the commands in flight on it with Command
  Aborted due to SQ Deletion; on a removal, it also replaces its mapping of
  BAR0, so the kernel's unbind does not wait for the client to close the
  device.

### Threads

The expected arrangement is several client processes at once, each allocating
buffers, creating queues and submitting admin commands, none of them
synchronising with any other. Making that safe is the server's job.

One thread reads every connection. Most requests are memory and are answered
where they are read: handing over the descriptors, carving a buffer from the
heap, giving one back, reporting what is held. A request is one packet on a
`SOCK_SEQPACKET` socket and is read only once it has arrived, so no client
can hold the thread by sending part of one.

What reaches the controller cannot be answered there. An admin command can run
as long as a Format, and creating or deleting a queue is a round trip of its
own, so those go to a thread per controller; so does releasing what a client
held, since giving a queue back means telling the controller. That is the
granularity the admin queue already has, because completions are reaped from
the head with no record of who submitted and a submission does not check that
the answer it takes is its own. One thread draining a queue of pending work is
what serialises it, so no lock is needed over it.

Three locks are involved. The server's own lock guards the connection table
and is never held across an admin command. The library lock, `xnvme_lock()`,
serialises the admin queue, as in any process using xNVMe, and an admin command
holds it for as long as it runs. The heap and the controllers' queue
identifiers have a lock of their own, held only while memory or an identifier
is taken or given back, so the reader answers a buffer request while a Format
runs.

Creating a queue takes the heap lock to allocate the queue's memory and
identifier, and then the library lock to send the Create commands; deleting a
queue sends the Delete commands first and frees afterwards. Both happen on the
controller's thread. Registering client memory takes a lock of its own on the
reader, so a registration does not wait for an admin command either.

The number of connections a server will hold at once is bounded, and by a
constant, since nothing about the hardware predicts it: a connection is a
client process, and most take one queue while some take none. The queues one
connection may hold are bounded by a constant as well, a separate limit and the
one that refuses with `-ENOSPC`; a controller that has run out of queues
refuses the Create instead, which the client sees as `-EIO`.

Within one client process, a queue belongs to one thread, as everywhere else
in xNVMe, but threads working separate queues are not expected to synchronise
with each other. The socket is the process's rather than the queue's or the
controller's, so asking for a queue, asking for a buffer and submitting an
admin command all meet on it, and a request and its reply are two calls that
must not interleave. The client serialises those so a caller does not have to.

A reply is never waited on. One thread answers every connection, so the server
sends without blocking, and a reply the socket cannot take waits in the
connection's outbox in upcie-ipc's `upcie_server.h` until the client reads.

### Liveness

The connection is the liveness signal. A client that exits cleanly hands its
queues and memory back; one that is killed mid-command does not, and the
socket closing is what tells the server to reclaim them, queues first so that
the controller loses its reach on an address before the address stops
resolving.

Nothing is left behind for anyone to clean up, and nothing has to be told
apart from debris: a socket that answers has a process behind it.

### Properties worth preserving

Three properties are easy to undo by accident and expensive to notice
afterwards, so they are worth naming.

A client holding several controllers keeps a mapping of BAR0 and a controller
base per controller. Sharing one across them makes every controller look like
whichever was opened first: the commands complete, the throughput looks
plausible, and the I/O lands on the wrong device.

Payload buffers are carved from hugepages of their own rather than sharing a
page with a queue. A controller is measurably slower at fetching submissions
and posting completions while payloads are written into the same 2 MiB page,
and first-fit will put them there unless the two allocations are kept apart.

A queue whose server has gone completes nothing, so a client watches its
connection and gives up on what is in flight once the socket closes and a
command timeout has passed. Without that a client drains forever, holding the
heap it maps and the hugepages behind it.

(sec-backends-upcie-cplane-vulns)=
## Limitations

### No isolation between processes

A client maps BAR0 and can therefore ring any doorbell and write `CC`, which
is to say it can reset the controller. What it maps is the whole of BAR0
rather than the doorbells it was given, so what a client can reach is not
bounded by what it was allocated: one that asked for a single queue can ring
the doorbells of every other queue on the controller, including queues held by
other clients. Under `vfio-pci` it also holds the device descriptor, and a GPU
client maps the same registers a second time through the BAR's sysfs resource,
which is the only mapping its kernels can be given.

Admission to the socket is therefore the whole of the boundary, and it is a
coarse one. The server admits a peer of its own user as a client, root as an
observer that may only ask for status, and refuses anybody else; a client in
turn refuses a server that runs as neither root nor the client's user, since the path lies in a
directory anyone can write and the client maps what the server hands over. It
is not quite the whole of what a client needs, either: a GPU
issuing its own I/O reaches the doorbells through the BAR's sysfs resource
rather than the descriptor it was handed, so that client needs privileges of
its own rather than only what the server gives it. Handing out only the
doorbell page a client was allocated would be finer, and the register layout
allows it where the page granularity happens to line up, but that is not what
this does. Clients are inside one trust domain by construction; where that is
unacceptable, the answer is the kernel driver, which arbitrates because it
owns the device.

### The message names the controller, so the socket does not have to

Every request carries the index of the device it is about, `dev_index`, and
the reply to `UPCIE_IPC_OP_STATUS` lists every device by its identifier, so a
client finds the index of the one it wants by matching on that identifier.

The alternative is a socket per controller, and then the file name is the
addressing. That costs more than it looks: a client has to know what a server
holds before it can ask what a server holds, a controller with an awkward
identifier has to be spelled the same way at both ends, and a process using
several controllers pays a connection for each. Naming the controller in the
message removes all three, and it is four bytes.

### The server has to be answering

Initialising, allocating and admin all depend on the server being responsive.
Under the arrangement this replaced, a server stuck in a poll loop blocked
nobody, because those were reads of shared memory. That is the price of having
one place where a policy could be applied and of a record that needs no lock.

### GPU clients

A client registers a dma-buf, for example of GPU memory, with
`xnvme_buf_register_dmabuf()`, describing it in a `struct xnvme_mem_info`, and
the server describes it to the controller, so I/O a client submits from the
host reaches that memory under either attachment mode. On `uio_pci_generic`
the server imports the dma-buf on behalf of the controller, so that the
exporter keeps the memory in the GPU where the controller can reach the GPU
over PCI. `amdgpu` does that from Linux 6.15, and moves every pinned buffer
before it. The controller needs a DMA mask above 32 bits for this, and
`uio_pci_generic` sets none: The mask is wide once the `nvme` driver has bound
the controller since boot. With vfio, with a mask of 32 bits, and where the
kernel refuses the controller, the server imports on behalf of uPCIe's misc
device, and `amdgpu` then moves the buffer to system memory. Behind an IOMMU,
a dma-buf that `IOMMU_IOAS_MAP_FILE` accepts, such as one a vfio-pci device
exports, is mapped with it. One exported by a GPU runtime is not accepted, and
its description is installed from the physical addresses behind it instead, by
the server here and by a process that opened the controller for itself. Either
way, a dma-buf registered again, for another controller, gets the description
it already has, so the addresses a client resolves through do not change, and
it stays mapped until its last registration is unregistered. `xnvme homi serve
--dmabuf-map` sets which path is taken: `auto`, the default, tries
`IOMMU_IOAS_MAP_FILE` and then the physical addresses, `map_file` and `map_pa`
take one of the two only, and a dma-buf the one path does not accept fails to
register. Without an IOMMU the dma-buf is described by its physical addresses,
the only path, and the server does not start with `map_file` or `map_pa`.
A registered address holds one dma-buf for the whole process: registering
another dma-buf at that address, also one of the same memory exported again,
returns `-EBUSY` through every controller. There is one registration
per dma-buf and controller, given back on `xnvme_buf_unregister()` or with the
connection.

The heap of a client on `upcie-cuda` or `upcie-hip` is registered the same
way when the client opens the controller, and so is a buffer the client
allocated itself when it hands it to `xnvme_buf_register()`. The heap of a HIP
client moves to system memory all the same, since the client imports it on
behalf of the misc device before the server does. HIP exports nothing smaller
than the buffer object a buffer lies in, so there it is one registration per
object, counted for the buffers in it.

A client can also register the memory buffer of a controller the server holds.
The server exports a range of the controller's doorbells, and of its CMB where
CMBLOC and CMBSZ report one, as a dma-buf on `DEVICE_REGION_EXPORT`. Registered
through another controller, the CMB is a target that controller transfers data
to and from without host memory in between.

The server also takes a request for a queue whose submission or completion
queue lies in a region a client registered. It resolves the queue's addresses
through its own copy of the registration's description, not the one in the
heap, and returns `-EBUSY` for unregistering memory a queue lies in until the
queue is freed. The upcie client of xNVMe asks for such a queue when
`xnvme_queue_create()` is given a placed or an external queue on a controller
that another process serves.

A host-driven GPU client asks the same way for a queue whose completion queue
alone lies in memory it registered, which is what `XNVME_QUEUE_P2P_CQ_MIRROR`
needs, and a GPU-issuing client for `XNVME_QUEUE_SQ_HOSTMEM`: the submission
queue and the PRP scratch stay in the server's heap and the controller
completes beside the client's data. The allocation the server returns names a
completion queue in its heap that the controller never writes; the client
mirrors into it. `upcie-cuda` keeps the completion queue in the heap it
registered at open; `upcie-hip` keeps it in uncached memory of its own outside
that heap, which it registers by itself, whole. A queue the GPU issues on has
both its queues in memory the client registered.

I/O the GPU issues itself needs no server at all: a controller this process
opened builds the same queue in the same device memory, and only the
identifier and the admin queue come from somewhere else. It does ask one more
thing of the platform. The controller's domain is not what decides: it
translates either way, through the one `vfio-pci` installs for it. The GPU
stays on its own driver and uses the default domain, and its doorbell writes
are translated there; where that domain translates, the client installs the
controller's BAR into it through the `iommu_map_pa` module, served or not,
since the mapping concerns the GPU's domain and not the controller's owner.
Without the module the queue is refused; see the GPU IOMMU domain section of
the CUDA backend page.
