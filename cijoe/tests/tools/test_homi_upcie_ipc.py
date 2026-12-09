"""
A homi server listens for clients of the uPCIe device server protocol at
/tmp/xnvme-homi-<id>-upcie.sock, serving its controllers in the order given
and from one heap. The client here is written from the message layouts in
upcie-ipc's upcie_ipc_msg.h, so these cases also check the server against the
protocol rather than against upcie-ipc's own client.
"""

import base64
from time import sleep

import pytest

from ..conftest import HomiServer, xnvme_parametrize
from .test_homi import _lblk_read, _served, _sock

_CLIENT_PY = r"""
import ctypes, fcntl, mmap, os, socket, struct, sys, time

ipc_path, case = sys.argv[1], sys.argv[2]

HDR = struct.Struct("<HHIIIII Q")  # msg_id, op, nbytes, flags, error, dev_index, nfds
OP_VERSION, OP_REGION_INFO, OP_DEVICE_RESET, OP_DMA_MAP, OP_DMA_UNMAP = 1, 3, 4, 5, 6
OP_ATTACH, OP_HEAP_ALLOC, OP_HEAP_FREE, OP_STATUS, OP_DOMAIN = 7, 8, 9, 11, 12
OP_REGION_EXPORT, OP_DETACH = 15, 16
NVME_CTRLR, NVME_ADMIN_CMD, NVME_QPAIR_ALLOC, NVME_QPAIR_FREE, NVME_CTRLR_RESET = 1, 2, 3, 5, 6
DMA_MAP_RW_DMABUF_ANY_IOVA = 0x1 | 0x2 | 0x4 | 0x8
DMA_MAP_R_DMABUF_ANY_IOVA = 0x1 | 0x4 | 0x8
DMA_MAP_NO_DESC = 0xFFFFFFFFFFFFFFFF
MAP_KIND_DMABUF = 4
TYPE_REPLY, FLAG_NO_REPLY, FLAG_ERROR = 0x1, 0x10, 0x20
ASPACE_NONE, ASPACE_IOMMUFD, ASPACE_TYPE1 = 1, 2, 3
ENODEV, EINVAL, ENOENT, EPERM, EBUSY = 19, 22, 2, 1, 16
HOSTMEM_SHARED_LUT, HOSTMEM_SHARED_ARITHMETIC = 1, 2

msg_id = 0
notices = []  # (op, dev_index, body) of each notice that came before a reply


def ask(s, op, body=b"", dev=0, fds=()):
    global msg_id
    msg_id += 1
    msg = HDR.pack(msg_id, op, HDR.size + len(body), 0, 0, dev, len(fds), 0) + body
    if fds:
        socket.send_fds(s, [msg], list(fds))
    else:
        s.sendall(msg)
    while True:
        data, fds, _, _ = socket.recv_fds(s, 65536, 8)
        if len(data) < HDR.size:
            raise SystemExit(f"op({op}): a reply of {len(data)} bytes")
        rid, rop, nbytes, flags, error, rdev, nfds, _ = HDR.unpack_from(data)
        if (flags & 0xF) == TYPE_REPLY or not flags & FLAG_NO_REPLY:
            break
        notices.append((rop, rdev, data[HDR.size :]))
    if (rid, rop, nbytes, flags & 0xF) != (msg_id, op, len(data), TYPE_REPLY):
        raise SystemExit(f"op({op}): reply id({rid}) op({rop}) nbytes({nbytes}) flags({flags})")
    if len(fds) != nfds:
        raise SystemExit(f"op({op}): header says nfds({nfds}), got {len(fds)}")
    return (error if flags & FLAG_ERROR else 0), data[HDR.size :], fds


def connect():
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.settimeout(10)
    s.connect(ipc_path)
    body = struct.pack("<HHIIIQ64s", 0, 1, 65536, 8, 0, 0, b"")
    err, rep, _ = ask(s, OP_VERSION, body)
    assert not err, f"VERSION: error({err})"
    major, minor = struct.unpack_from("<HH", rep)
    assert (major, minor) == (0, 1), f"VERSION: {major}.{minor}"
    domain = rep[24:88].split(b"\0")[0].decode()
    assert domain == "nvme 1", f"VERSION: domain({domain!r})"
    return s


def nvme(s, op, body=b"", dev=0):
    err, rep, _ = ask(s, OP_DOMAIN, struct.pack("<II", op, 0) + body, dev)
    return err, rep[8:]


def qpair_alloc(s, depth, dev=0, sq=(0, 0), cq=(0, 0), flags=0):
    # Each of sq and cq a (region, offset); region 0 is NVME_IPC_QUEUE_IN_HEAP
    body = bytes(32) + struct.pack("<QQQQHHI", *sq, *cq, depth, 0, flags)
    err, rep = nvme(s, NVME_QPAIR_ALLOC, body, dev)
    if err:
        return err, None
    sq, cq, prp, qid, qdepth, _ = struct.unpack_from("<QQQIHH", rep)
    return 0, {"sq": sq, "cq": cq, "prp": prp, "qid": qid, "depth": qdepth}


def qpair_free(s, qid, dev=0):
    err, rep = nvme(s, NVME_QPAIR_FREE, struct.pack("<II", qid, 0), dev)
    # The reply is struct nvme_ipc_qpair_free, as the command was
    assert err or len(rep) == 8, f"QPAIR_FREE: a reply of {len(rep)} bytes after the header"
    return err


def heap_iova(heap, desc_offset, offset):
    # The heap's description, struct hostmem_shared_desc, as the server left it
    _, kind, _, base, nphys, shift = struct.unpack_from("<IIQQII", heap, desc_offset)
    if kind == HOSTMEM_SHARED_ARITHMETIC:
        return base + offset
    assert kind == HOSTMEM_SHARED_LUT and offset >> shift < nphys, f"desc kind({kind})"
    phys = struct.unpack_from("<Q", heap, desc_offset + 32 + 8 * (offset >> shift))[0]
    return phys + (offset & ((1 << shift) - 1))


def attach(s, dev=0):
    err, rep, fds = ask(s, OP_ATTACH, bytes(48), dev)
    if err:
        return err, None, fds
    heap_nbytes, desc_offset, ioas_id, kind, policy, aspace_fd, arrangement, bdf = (
        struct.unpack_from("<QQIBBBB16s", rep)
    )
    return 0, {
        "heap_nbytes": heap_nbytes,
        "desc_offset": desc_offset,
        "kind": kind,
        "aspace_fd": aspace_fd,
        "bdf": bdf.split(b"\0")[0].decode(),
    }, fds


def heap_alloc(s, nbytes, align=0, region=False):
    err, rep, _ = ask(s, OP_HEAP_ALLOC, struct.pack("<QQQQ", nbytes, align, 0, 0))
    if err:
        return err, None
    offset, handle = struct.unpack_from("<QQ", rep, 16)
    return 0, ((offset, handle) if region else offset)


def heap_free(s, offset):
    err, _, _ = ask(s, OP_HEAP_FREE, struct.pack("<QQQQ", 0, 0, offset, 0))
    return err


def status(s):
    err, rep, _ = ask(s, OP_STATUS)
    assert not err, f"STATUS: error({err})"
    nbytes, dom_n, hdr_n, dev_n, as_n, map_n, cl_n, ndevs, nas, nmaps, ncl = struct.unpack_from(
        "<IIHHHHHHHHH", rep
    )
    # The NVMe domain's blob: struct nvme_ipc_status, then an entry per controller
    nctrlrs, ctrlr_n = struct.unpack_from("<II", rep, nbytes)
    assert dom_n == 8 + nctrlrs * ctrlr_n, f"STATUS: domain blob of {dom_n} bytes"
    nqpairs = [
        struct.unpack_from("<HHI", rep, nbytes + 8 + i * ctrlr_n)[2] for i in range(nctrlrs)
    ]
    ndmabufs = [
        struct.unpack_from("<I", rep, nbytes + 8 + i * ctrlr_n + 8)[0] for i in range(nctrlrs)
    ] if ctrlr_n >= 12 else None
    at = hdr_n
    devs = []
    for _ in range(ndevs):
        devs.append(rep[at : at + 16].split(b"\0")[0].decode())
        at += dev_n
    heap_used = None
    for _ in range(nas):
        _, _, _, _, heap_nbytes, used = struct.unpack_from("<BBHIQQ", rep, at)
        if heap_nbytes:
            heap_used = used
        at += as_n
    dmabufs = 0
    for _ in range(nmaps):
        dmabufs += rep[at + 36] == MAP_KIND_DMABUF
        at += map_n
    return {
        "devs": devs,
        "heap_used": heap_used,
        "nclients": ncl,
        "dmabufs": dmabufs,
        "nqpairs": nqpairs,
        "ndmabufs": ndmabufs,
    }


class Queue:
    # An I/O queue pair of depth 2 on controller `dev`, one command at a time

    def __init__(self, s, dev):
        err, rep = nvme(s, NVME_CTRLR, dev=dev)
        assert not err, f"CTRLR of controller {dev}: error({err})"
        self.stride = 4 << ((struct.unpack_from("<Q", rep)[0] >> 32) & 0xF)
        err, rep, rfds = ask(s, OP_REGION_INFO, struct.pack("<IIIIQQ", 32, 0, 0, 0, 0, 0), dev)
        assert not err and rfds, f"REGION_INFO of BAR0 of controller {dev}: error({err})"
        _, _, _, _, size, offset = struct.unpack_from("<IIIIQQ", rep)
        self.bar0 = mmap.mmap(rfds[0], size, offset=offset)
        err, qp = qpair_alloc(s, 2, dev)
        assert not err, f"QPAIR_ALLOC on controller {dev}: error({err})"
        self.s, self.dev, self.qp = s, dev, qp
        self.tail, self.head, self.phase, self.cid = 0, 0, 1, 0

    def submit(self, heap, opc, slba, prp1, prp2):
        qp = self.qp
        self.cid += 1
        sqe = struct.pack(
            "<BBHIQQQQIIIIII", opc, 0, self.cid, 1, 0, 0, prp1, prp2,
            slba & 0xFFFFFFFF, slba >> 32, 0, 0, 0, 0,
        )
        heap[qp["sq"] + 64 * self.tail : qp["sq"] + 64 * (self.tail + 1)] = sqe
        self.tail = (self.tail + 1) % qp["depth"]
        ctypes.c_uint32.from_buffer(self.bar0, 0x1000 + 2 * qp["qid"] * self.stride).value = (
            self.tail
        )
        cqe = qp["cq"] + 16 * self.head
        for _ in range(500):
            sts = struct.unpack_from("<H", heap, cqe + 14)[0]
            if (sts & 1) == self.phase:
                break
            time.sleep(0.01)
        else:
            raise SystemExit(f"controller {self.dev} qid({qp['qid']}): no completion")
        self.head = (self.head + 1) % qp["depth"]
        if not self.head:
            self.phase ^= 1
        ctypes.c_uint32.from_buffer(
            self.bar0, 0x1000 + (2 * qp["qid"] + 1) * self.stride
        ).value = self.head
        return sts >> 1

    def free(self):
        assert not qpair_free(self.s, self.qp["qid"], self.dev), "QPAIR_FREE"
        self.bar0.close()


def csi_of_nsid1(s, heap, heap_desc, buf, dev):
    # The CSI of namespace 1 of controller `dev`, from Identify CNS 3, through `buf`
    heap[buf : buf + 4096] = bytes(4096)
    cmd = struct.pack(
        "<BBHIQQQQIIIIII", 0x06, 0, 0, 1, 0, 0, heap_iova(heap, heap_desc, buf), 0,
        3, 0, 0, 0, 0, 0,
    )
    err, rep = nvme(s, NVME_ADMIN_CMD, cmd + bytes(16), dev)
    assert not err, f"ADMIN_CMD Identify CNS 3 on controller {dev}: error({err})"
    sts = struct.unpack_from("<H", rep, 64 + 14)[0]
    assert not (sts >> 1), f"Identify CNS 3 on controller {dev}: status({sts >> 1:#x})"
    csi, pos = 0, buf
    while pos < buf + 4096 and heap[pos]:
        nidt, nidl = heap[pos], heap[pos + 1]
        if nidt == 4:
            csi = heap[pos + 4]
        pos += 4 + nidl
    return csi


if case == "attach":
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    assert att["heap_nbytes"], "ATTACH passed no heap"
    assert att["desc_offset"] < att["heap_nbytes"], f"ATTACH: {att}"
    assert att["kind"] in (ASPACE_NONE, ASPACE_IOMMUFD, ASPACE_TYPE1), f"ATTACH: kind({att['kind']})"
    assert len(fds) == 1 + att["aspace_fd"], f"ATTACH: {len(fds)} descriptors for {att}"
    heap = os.fstat(fds[0])
    assert heap.st_size >= att["heap_nbytes"], f"heap fd of {heap.st_size} bytes"

    assert status(s)["devs"][0] == att["bdf"], "STATUS and ATTACH name other devices"

    err, _, _ = attach(s, dev=64)
    assert err == ENODEV, f"ATTACH of device 64: error({err})"
    print(f"attached {att['bdf']} aspace_kind {att['kind']}")

elif case == "heap":
    s = connect()
    err, _, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)

    before = status(s)["heap_used"]
    taken = []
    for nbytes, align in ((4096, 0), (4096, 65536), (3 << 20, 0)):
        err, offset = heap_alloc(s, nbytes, align)
        assert not err, f"HEAP_ALLOC({nbytes}, {align}): error({err})"
        assert not align or offset % align == 0, f"offset({offset:#x}) for align({align})"
        assert offset + nbytes <= len(heap), f"offset({offset:#x}) past the heap"
        taken.append((offset, nbytes))
    taken.sort()
    for (a, an), (b, _) in zip(taken, taken[1:]):
        assert a + an <= b, f"allocations overlap: {taken}"
    assert status(s)["heap_used"] > before, "STATUS heap_used did not grow"

    assert heap_alloc(s, 0)[0] == EINVAL, "HEAP_ALLOC of zero bytes"
    assert heap_alloc(s, 4096, 3)[0] == EINVAL, "HEAP_ALLOC aligned to 3"
    for offset, _ in taken:
        assert not heap_free(s, offset), f"HEAP_FREE({offset:#x})"
    assert heap_free(s, taken[0][0]) == ENOENT, "a second HEAP_FREE"
    assert status(s)["heap_used"] == before, "HEAP_FREE gave back less than was taken"
    print("heap ok")

elif case == "dmabuf":
    nbytes = 2 << 20
    memfd = os.memfd_create("homi-upcie-ipc", os.MFD_ALLOW_SEALING)
    os.ftruncate(memfd, nbytes)
    fcntl.fcntl(memfd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK)
    udev = os.open("/dev/udmabuf", os.O_RDWR)
    create = bytearray(struct.pack("<IIQQ", memfd, 0x01, 0, nbytes))
    dmabuf = fcntl.ioctl(udev, 0x40187542, create, True)  # UDMABUF_CREATE

    s = connect()
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    before = status(s)["dmabufs"]

    body = struct.pack("<IIQQQQIIQ", 56, DMA_MAP_RW_DMABUF_ANY_IOVA, 0, 0, nbytes, 0, 4096, 0, 0)
    err, rep, _ = ask(s, OP_DMA_MAP, body, fds=[dmabuf])
    assert not err, f"DMA_MAP of a udmabuf: error({err})"
    desc_offset, region = struct.unpack_from("<Q", rep, 32)[0], struct.unpack_from("<Q", rep, 48)[0]
    assert desc_offset != DMA_MAP_NO_DESC, "DMA_MAP gave no description of the dma-buf"
    assert region, "DMA_MAP gave no region"
    assert status(s)["dmabufs"] == before + 1, "STATUS does not list the dma-buf"

    unmap = struct.pack("<IIQQ", 24, 0, region, 0)
    err, _, _ = ask(s, OP_DMA_UNMAP, unmap)
    assert not err, f"DMA_UNMAP: error({err})"
    err, _, _ = ask(s, OP_DMA_UNMAP, unmap)
    assert err == ENOENT, f"a second DMA_UNMAP: error({err})"
    assert status(s)["dmabufs"] == before, "STATUS still lists the dma-buf"
    print("dmabuf mapped")

elif case == "dmabuf-every":
    nbytes = 2 << 20
    memfd = os.memfd_create("homi-upcie-ipc", os.MFD_ALLOW_SEALING)
    os.ftruncate(memfd, nbytes)
    fcntl.fcntl(memfd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK)
    mem = mmap.mmap(memfd, nbytes)
    mem[:] = b"\xa5" * nbytes
    udev = os.open("/dev/udmabuf", os.O_RDWR)
    create = bytearray(struct.pack("<IIQQ", memfd, 0x01, 0, nbytes))
    dmabuf = fcntl.ioctl(udev, 0x40187542, create, True)  # UDMABUF_CREATE

    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    ndevs = len(status(s)["devs"])
    if ndevs < 2:
        print("dmabuf-every one controller")
        raise SystemExit(0)

    before = status(s)["ndmabufs"]
    assert before is not None, "STATUS: no count of dma-bufs per controller"
    body = struct.pack("<IIQQQQIIQ", 56, DMA_MAP_RW_DMABUF_ANY_IOVA, 0, 0, nbytes, 0, 4096, 0, 0)
    err, rep, _ = ask(s, OP_DMA_MAP, body, fds=[dmabuf])
    assert not err, f"DMA_MAP of a udmabuf through controller 0: error({err})"
    desc_offset, region = struct.unpack_from("<Q", rep, 32)[0], struct.unpack_from("<Q", rep, 48)[0]
    assert desc_offset != DMA_MAP_NO_DESC, "DMA_MAP gave no description of the dma-buf"
    # Whether or not the controllers share an IOMMU domain, each must count the dma-buf
    mapped = status(s)["ndmabufs"]
    assert mapped == [n + 1 for n in before], f"dma-bufs per controller {before} -> {mapped}"

    err, idfy = heap_alloc(s, 4096, 4096)
    assert not err, f"HEAP_ALLOC: error({err})"

    # Read LBA 0 of namespace 1 through each controller into a page of its own; 8 KiB each,
    # so an LBA with metadata inline crosses into PRP2 rather than past the slot
    nread = 0
    for dev in range(ndevs):
        if dev:
            err, _, _ = attach(s, dev)
            assert not err, f"ATTACH of controller {dev}: error({err})"
        # Opcode 0x02 reads in the NVM and Zoned Namespace command sets, CSI 0 and 2: skip a
        # namespace whose Namespace Identification Descriptor list, Identify CNS 3, gives
        # another CSI in a descriptor of type 4
        heap[idfy : idfy + 4096] = bytes(4096)
        cmd = struct.pack(
            "<BBHIQQQQIIIIII", 0x06, 0, 0, 1, 0, 0, heap_iova(heap, att["desc_offset"], idfy), 0,
            3, 0, 0, 0, 0, 0,
        )
        err, rep = nvme(s, NVME_ADMIN_CMD, cmd + bytes(16), dev)
        assert not err, f"ADMIN_CMD Identify CNS 3 on controller {dev}: error({err})"
        sts = struct.unpack_from("<H", rep, 64 + 14)[0]
        assert not (sts >> 1), f"Identify CNS 3 on controller {dev}: status({sts >> 1:#x})"
        csi, pos = 0, idfy
        while pos < idfy + 4096 and heap[pos]:
            nidt, nidl = heap[pos], heap[pos + 1]
            if nidt == 4:
                csi = heap[pos + 4]
            pos += 4 + nidl
        if csi not in (0, 2):
            continue
        err, rep = nvme(s, NVME_CTRLR, dev=dev)
        assert not err, f"CTRLR of controller {dev}: error({err})"
        stride = 4 << ((struct.unpack_from("<Q", rep)[0] >> 32) & 0xF)
        err, rep, rfds = ask(s, OP_REGION_INFO, struct.pack("<IIIIQQ", 32, 0, 0, 0, 0, 0), dev)
        assert not err and rfds, f"REGION_INFO of BAR0 of controller {dev}: error({err})"
        _, _, _, _, size, offset = struct.unpack_from("<IIIIQQ", rep)
        bar0 = mmap.mmap(rfds[0], size, offset=offset)
        err, qp = qpair_alloc(s, 2, dev)
        assert not err, f"QPAIR_ALLOC on controller {dev}: error({err})"
        qid, slot = qp["qid"], dev * 8192

        # Without an IOMMU the dma-buf's pages are not contiguous: each PRP resolves through the
        # description, not by an offset from the IOVA of the first page
        prp1 = heap_iova(heap, desc_offset, slot)
        prp2 = heap_iova(heap, desc_offset, slot + 4096)
        sqe = struct.pack("<BBHIQQQQIIIIII", 0x02, 0, 1, 1, 0, 0, prp1, prp2, 0, 0, 0, 0, 0, 0)
        heap[qp["sq"] : qp["sq"] + 64] = sqe
        ctypes.c_uint32.from_buffer(bar0, 0x1000 + 2 * qid * stride).value = 1
        for _ in range(500):
            sts = struct.unpack_from("<H", heap, qp["cq"] + 14)[0]
            if sts & 1:
                break
            time.sleep(0.01)
        else:
            raise SystemExit(f"controller {dev} qid({qid}): no completion")
        ctypes.c_uint32.from_buffer(bar0, 0x1000 + (2 * qid + 1) * stride).value = 1
        assert not (sts >> 1), f"the read on controller {dev} completed with status({sts >> 1:#x})"
        assert mem[slot : slot + 512] != b"\xa5" * 512, f"controller {dev} wrote nothing"
        assert not qpair_free(s, qid, dev), f"QPAIR_FREE({qid}) on controller {dev}"
        bar0.close()
        nread += 1
    assert nread > 1, f"read through {nread} of {ndevs} controllers"
    assert not heap_free(s, idfy), "HEAP_FREE of the Identify buffer"

    unmap = struct.pack("<IIQQ", 24, 0, region, 0)
    err, _, _ = ask(s, OP_DMA_UNMAP, unmap)
    assert not err, f"DMA_UNMAP: error({err})"
    after = status(s)["ndmabufs"]
    assert after == before, f"dma-bufs per controller {before} -> {after} after DMA_UNMAP"
    print(f"dmabuf-every read through {nread} of {ndevs} controllers")

elif case == "dmabuf-readonly":
    nbytes = 2 << 20
    memfd = os.memfd_create("homi-upcie-ipc", os.MFD_ALLOW_SEALING)
    os.ftruncate(memfd, nbytes)
    fcntl.fcntl(memfd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK)
    mem = mmap.mmap(memfd, nbytes)
    mem[:] = b"\xa5" * nbytes
    udev = os.open("/dev/udmabuf", os.O_RDWR)
    create = bytearray(struct.pack("<IIQQ", memfd, 0x01, 0, nbytes))
    dmabuf = fcntl.ioctl(udev, 0x40187542, create, True)  # UDMABUF_CREATE

    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    # Without an IOMMU the controller reaches the pages by their bus addresses, and nothing
    # stops it writing them
    if att["kind"] == ASPACE_NONE:
        print("dmabuf-readonly not enforced without an IOMMU")
        raise SystemExit(0)
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    err, idfy = heap_alloc(s, 4096, 4096)
    assert not err, f"HEAP_ALLOC: error({err})"
    if csi_of_nsid1(s, heap, att["desc_offset"], idfy, 0) not in (0, 2):
        print("dmabuf-readonly controller 0 does not read with the NVM Read command")
        raise SystemExit(0)

    body = struct.pack("<IIQQQQIIQ", 56, DMA_MAP_R_DMABUF_ANY_IOVA, 0, 0, nbytes, 0, 4096, 0, 0)
    err, rep, _ = ask(s, OP_DMA_MAP, body, fds=[dmabuf])
    if err:
        print(f"dmabuf-readonly not mapped: error({err})")
        raise SystemExit(0)
    desc_offset, region = struct.unpack_from("<Q", rep, 32)[0], struct.unpack_from("<Q", rep, 48)[0]
    assert desc_offset != DMA_MAP_NO_DESC, "DMA_MAP gave no description of the dma-buf"

    # A Read has the controller write the dma-buf, which it may only read. The IOMMU drops the
    # writes, which are posted, so the Read may still complete successfully
    q = Queue(s, 0)
    sts = q.submit(heap, 0x02, 0, heap_iova(heap, desc_offset, 0), heap_iova(heap, desc_offset, 4096))
    assert mem[:8192] == b"\xa5" * 8192, "the controller wrote a dma-buf mapped for reading only"
    q.free()

    unmap = struct.pack("<IIQQ", 24, 0, region, 0)
    err, _, _ = ask(s, OP_DMA_UNMAP, unmap)
    assert not err, f"DMA_UNMAP: error({err})"
    assert not heap_free(s, idfy), "HEAP_FREE"
    print(f"dmabuf-readonly left as it was; the Read completed with status({sts:#x})")

elif case == "dmabuf-cmb":
    # A range at the start of a controller's memory buffer, as QEMU places it at offset 0 of
    # its BAR: the first BAR from 2 to 5 that REGION_EXPORT exports at offset 0 holds it
    nbytes = 1 << 20
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    ndevs = len(status(s)["devs"])

    cmb = None
    for dev in range(1, ndevs):
        err, _, _ = attach(s, dev)
        assert not err, f"ATTACH of controller {dev}: error({err})"
        for bir in (2, 3, 4, 5):
            err, _, efds = ask(s, OP_REGION_EXPORT, struct.pack("<IIQQ", bir, 0, 0, nbytes), dev)
            if err in (25, 95):  # ENOTTY, EOPNOTSUPP: the kernel or the attachment cannot export
                print(f"dmabuf-cmb export unsupported error({err})")
                raise SystemExit(0)
            if not err:
                assert len(efds) == 1, f"REGION_EXPORT gave {len(efds)} descriptors"
                cmb = (dev, bir, efds[0])
                break
            assert err == 13, f"REGION_EXPORT({bir}) of controller {dev}: error({err})"
        if cmb:
            break
    if not cmb:
        print("dmabuf-cmb no controller memory buffer")
        raise SystemExit(0)
    dev_cmb, bir, dmabuf = cmb
    assert "dmabuf" in os.readlink(f"/proc/self/fd/{dmabuf}"), "REGION_EXPORT gave no dma-buf"

    err, buf = heap_alloc(s, 8192, 4096)
    assert not err, f"HEAP_ALLOC: error({err})"
    if csi_of_nsid1(s, heap, att["desc_offset"], buf, 0) not in (0, 2):
        print("dmabuf-cmb controller 0 does not read with the NVM Read command")
        raise SystemExit(0)

    body = struct.pack("<IIQQQQIIQ", 56, DMA_MAP_RW_DMABUF_ANY_IOVA, 0, 0, nbytes, 0, 4096, 0, 0)
    err, rep, _ = ask(s, OP_DMA_MAP, body, fds=[dmabuf])
    assert not err, f"DMA_MAP of the memory buffer of controller {dev_cmb}: error({err})"
    cmb_desc, region = struct.unpack_from("<Q", rep, 32)[0], struct.unpack_from("<Q", rep, 48)[0]
    assert cmb_desc != DMA_MAP_NO_DESC, "DMA_MAP gave no description of the dma-buf"

    # Controller 0 moves a block from LBA 8 to LBA 16 through the peer's memory buffer: written
    # from the heap, read into the buffer, written from the buffer, and read back into the heap
    q = Queue(s, 0)
    hprp = (heap_iova(heap, att["desc_offset"], buf), heap_iova(heap, att["desc_offset"], buf + 4096))
    cprp = (heap_iova(heap, cmb_desc, 0), heap_iova(heap, cmb_desc, 4096))
    pattern = os.urandom(512)
    for slba, data in ((8, pattern), (16, b"\x5a" * 512)):
        heap[buf : buf + 8192] = data + bytes(8192 - len(data))
        assert not q.submit(heap, 0x01, slba, *hprp), f"write of LBA {slba} from the heap"
    assert not q.submit(heap, 0x02, 8, *cprp), "read of LBA 8 into the memory buffer"
    assert not q.submit(heap, 0x01, 16, *cprp), "write of LBA 16 from the memory buffer"
    heap[buf : buf + 8192] = bytes(8192)
    assert not q.submit(heap, 0x02, 16, *hprp), "read of LBA 16 into the heap"
    assert heap[buf : buf + 512] == pattern, "LBA 16 does not hold what LBA 8 held"
    q.free()

    unmap = struct.pack("<IIQQ", 24, 0, region, 0)
    err, _, _ = ask(s, OP_DMA_UNMAP, unmap)
    assert not err, f"DMA_UNMAP: error({err})"
    assert not heap_free(s, buf), "HEAP_FREE"
    print(f"dmabuf-cmb moved a block through BAR{bir} of controller {dev_cmb}")

elif case == "ctrlr":
    s = connect()
    err, _ = nvme(s, NVME_CTRLR)
    assert err == EPERM, f"CTRLR before ATTACH: error({err})"
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    err, rep = nvme(s, NVME_CTRLR)
    assert not err, f"CTRLR: error({err})"
    cap, cc, timeout_ms, admin_timeout_ms, nsqa, ncqa = struct.unpack_from("<QIIIHH", rep)
    assert cap and (cc & 0x1), f"CTRLR: cap({cap:#x}) cc({cc:#x}), not enabled"
    assert timeout_ms and admin_timeout_ms, f"CTRLR: timeouts {timeout_ms} {admin_timeout_ms}"
    assert nsqa and ncqa, f"CTRLR: nsqa({nsqa}) ncqa({ncqa})"
    err, _ = nvme(s, 99)
    assert err == 38, f"an unknown NVMe op: error({err})"  # ENOSYS
    print(f"ctrlr nsqa {nsqa} ncqa {ncqa}")

elif case == "doorbells":
    s = connect()
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    err, rep = nvme(s, NVME_CTRLR)
    assert not err, f"CTRLR: error({err})"
    cap, _, _, _, nsqa, ncqa = struct.unpack_from("<QIIIHH", rep)
    # CQ head doorbell of the last queue the controller allocated, by CAP.DSTRD
    cqhdbl = 0x1000 + (2 * max(nsqa, ncqa) + 1) * (4 << ((cap >> 32) & 0xF))
    end = (cqhdbl + 4 + 4095) & ~4095

    def export(index, offset, nbytes):
        err, _, fds = ask(s, OP_REGION_EXPORT, struct.pack("<IIQQ", index, 0, offset, nbytes))
        return err, fds

    # Checked before the export, so a kernel that cannot export does not skip them.
    # BAR1 is the upper half of the 64-bit BAR0, so no memory buffer can be there either
    for index, offset, nbytes in ((0, 0, 4096), (0, 0x1000, end), (1, 0x1000, 4096)):
        err, _ = export(index, offset, nbytes)
        assert err == 13, f"REGION_EXPORT({index}, {offset:#x}, {nbytes}): error({err})"

    err, fds = export(0, 0x1000, end - 0x1000)
    if err in (25, 95):  # ENOTTY, EOPNOTSUPP: the kernel or the attachment cannot export
        print(f"doorbells unsupported error({err})")
        raise SystemExit(0)
    assert not err and len(fds) == 1, f"REGION_EXPORT of the doorbells: error({err})"
    link = os.readlink(f"/proc/self/fd/{fds[0]}")
    assert "dmabuf" in link, f"REGION_EXPORT gave {link!r}, not a dma-buf"
    print(f"doorbells exported {end - 0x1000}")

elif case == "admin":
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    err, offset = heap_alloc(s, 4096, 4096)
    assert not err, f"HEAP_ALLOC: error({err})"
    heap[offset : offset + 4096] = bytes(4096)
    iova = heap_iova(heap, att["desc_offset"], offset)

    # Identify Controller into the client's buffer: opc 0x06, CNS 1
    cmd = struct.pack("<BBHIQQQQIIIIII", 0x06, 0, 0, 0, 0, 0, iova, 0, 1, 0, 0, 0, 0, 0)
    err, rep = nvme(s, NVME_ADMIN_CMD, cmd + bytes(16))
    assert not err, f"ADMIN_CMD Identify: error({err})"
    status_field = struct.unpack_from("<H", rep, 64 + 14)[0]
    assert not (status_field >> 1), f"Identify: status({status_field:#x})"
    vid = struct.unpack_from("<H", heap, offset)[0]
    sn = bytes(heap[offset + 4 : offset + 24]).decode(errors="replace").strip()
    assert vid and sn, f"Identify left vid({vid:#x}) sn({sn!r})"

    # Get Features Number of Queues, which takes no buffer, completes with the count
    cmd = struct.pack("<BBHIQQQQIIIIII", 0x0A, 0, 0, 0, 0, 0, 0, 0, 0x7, 0, 0, 0, 0, 0)
    err, rep = nvme(s, NVME_ADMIN_CMD, cmd + bytes(16))
    assert not err, f"ADMIN_CMD Get Features: error({err})"

    # The I/O queues are the server's to create and delete
    for opc in (0x00, 0x01, 0x04, 0x05, 0x7C, 0x0C):
        cmd = struct.pack("<B63x", opc)
        err, _ = nvme(s, NVME_ADMIN_CMD, cmd + bytes(16))
        assert err == EPERM, f"ADMIN_CMD opc({opc:#x}): error({err})"
    assert not heap_free(s, offset), "HEAP_FREE"
    print(f"admin vid {vid:#06x} sn {sn}")

elif case == "reset":
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    err, buf = heap_alloc(s, 4096, 4096)
    assert not err, f"HEAP_ALLOC: error({err})"
    prp = heap_iova(heap, att["desc_offset"], buf)
    q = Queue(s, 0)
    assert not q.submit(heap, 0x02, 0, prp, 0), "read of LBA 0 before the reset"

    o = connect()
    err, _, _ = attach(o)
    assert not err, f"ATTACH of a second client: error({err})"
    assert ask(s, OP_DEVICE_RESET)[0] == EBUSY, "DEVICE_RESET with another client attached"
    o.close()
    # The server releases the other client after its connection closes
    for _ in range(100):
        err = ask(s, OP_DEVICE_RESET)[0]
        if err != EBUSY:
            break
        time.sleep(0.1)
    assert not err, f"DEVICE_RESET: error({err})"
    resets = [
        struct.unpack_from("<I", body, 8)[0]
        for (op, dev, body) in notices
        if op == OP_DOMAIN and dev == 0 and struct.unpack_from("<I", body)[0] == NVME_CTRLR_RESET
    ]
    assert len(resets) == 1, f"CTRLR_RESET notices before the reply: {notices}"

    # The reset deleted the queue pair, so QPAIR_FREE frees its memory without a delete
    q.free()
    q = Queue(s, 0)
    assert not q.submit(heap, 0x02, 0, prp, 0), "read of LBA 0 after the reset"
    q.free()
    assert not heap_free(s, buf), "HEAP_FREE"
    print(f"reset generation {resets[0]}")

elif case == "qpair":
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap_nbytes = att["heap_nbytes"]
    before = status(s)["nqpairs"][0]

    taken = []
    for _ in range(2):
        err, qp = qpair_alloc(s, 64)
        assert not err, f"QPAIR_ALLOC: error({err})"
        assert qp["qid"] and qp["depth"] == 64, f"QPAIR_ALLOC: {qp}"
        for key in ("sq", "cq", "prp"):
            assert qp[key] < heap_nbytes, f"QPAIR_ALLOC: {key} past the heap: {qp}"
        taken.append(qp)
    assert taken[0]["qid"] != taken[1]["qid"], f"one qid twice: {taken}"
    assert status(s)["nqpairs"][0] == before + 2, "STATUS does not count the queue pairs"

    assert qpair_alloc(s, 1)[0] == EINVAL, "QPAIR_ALLOC of depth 1"
    o = connect()
    err, _, _ = attach(o)
    assert not err, f"ATTACH of a second client: error({err})"
    assert qpair_free(o, taken[0]["qid"]) == ENOENT, "QPAIR_FREE of another client's qid"

    for qp in taken:
        assert not qpair_free(s, qp["qid"]), f"QPAIR_FREE({qp['qid']})"
    assert qpair_free(s, taken[0]["qid"]) == ENOENT, "a second QPAIR_FREE"
    assert status(s)["nqpairs"][0] == before, "STATUS still counts the queue pairs"
    print(f"qpairs {taken[0]['qid']} {taken[1]['qid']}")

elif case == "placed":
    s = connect()
    err, att, fds = attach(s)
    assert not err, f"ATTACH: error({err})"
    heap = mmap.mmap(fds[0], os.fstat(fds[0]).st_size)
    err, rep = nvme(s, NVME_CTRLR)
    assert not err, f"CTRLR: error({err})"
    dstrd = (struct.unpack_from("<Q", rep)[0] >> 32) & 0xF

    taken = {}
    for name in ("sq", "cq", "data"):
        err, taken[name] = heap_alloc(s, 4096, 4096, region=True)
        assert not err, f"HEAP_ALLOC of the {name}: error({err})"
        heap[taken[name][0] : taken[name][0] + 4096] = bytes(4096)
    sq_off, sq_region = taken["sq"]
    cq_off, cq_region = taken["cq"]

    assert qpair_alloc(s, 64, sq=(0, 4096))[0] == EINVAL, "a heap SQ at an offset"
    assert qpair_alloc(s, 64, flags=1)[0] == EINVAL, "flags not zero"
    err, qp = qpair_alloc(s, 64, sq=(sq_region, 0), cq=(cq_region, 0))
    assert not err, f"QPAIR_ALLOC placed: error({err})"
    qid = qp["qid"]

    # Read LBA 0 of namespace 1 through the placed queues, ringing the doorbells in BAR0
    info = struct.pack("<IIIIQQ", 32, 0, 0, 0, 0, 0)
    err, rep, rfds = ask(s, OP_REGION_INFO, info)
    assert not err and rfds, f"REGION_INFO of BAR0: error({err})"
    _, _, _, _, size, offset = struct.unpack_from("<IIIIQQ", rep)
    bar0 = mmap.mmap(rfds[0], size, offset=offset)
    iova = heap_iova(heap, att["desc_offset"], taken["data"][0])
    sqe = struct.pack("<BBHIQQQQIIIIII", 0x02, 0, 1, 1, 0, 0, iova, 0, 0, 0, 0, 0, 0, 0)
    heap[sq_off : sq_off + 64] = sqe
    stride = 4 << dstrd
    ctypes.c_uint32.from_buffer(bar0, 0x1000 + 2 * qid * stride).value = 1
    for _ in range(500):
        sts = struct.unpack_from("<H", heap, cq_off + 14)[0]
        if sts & 1:
            break
        time.sleep(0.01)
    else:
        raise SystemExit(f"qid({qid}): no completion in the placed CQ")
    ctypes.c_uint32.from_buffer(bar0, 0x1000 + (2 * qid + 1) * stride).value = 1
    assert not (sts >> 1), f"the read completed with status({sts >> 1:#x})"

    assert not qpair_free(s, qid), f"QPAIR_FREE({qid})"
    for name in ("sq", "cq", "data"):
        assert not heap_free(s, taken[name][0]), f"HEAP_FREE of the {name}"
    print(f"placed qid {qid}")

elif case == "release":
    s = connect()
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    o = connect()
    err, _, _ = attach(o)
    assert not err, f"ATTACH of a second client: error({err})"
    before = status(o)
    err, qp = qpair_alloc(s, 32)
    assert not err, f"QPAIR_ALLOC: error({err})"
    assert status(o)["nqpairs"][0] == before["nqpairs"][0] + 1
    s.close()
    for _ in range(100):
        now = status(o)
        if now["nqpairs"] == before["nqpairs"] and now["heap_used"] == before["heap_used"]:
            break
        time.sleep(0.1)
    else:
        raise SystemExit(f"queue pair {qp['qid']} outlived its client: {now}")

    # The qid is free again, so the controller deleted the queues
    err, again = qpair_alloc(o, 32)
    assert not err, f"QPAIR_ALLOC after the release: error({err})"
    assert not qpair_free(o, again["qid"])
    print(f"released qid {qp['qid']}")

elif case == "detach":
    s = connect()
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    err, qp = qpair_alloc(s, 64)
    assert not err, f"QPAIR_ALLOC: error({err})"
    assert ask(s, OP_DETACH)[0] == EBUSY, "DETACH while holding a queue pair"
    assert not qpair_free(s, qp["qid"]), "QPAIR_FREE after the refused DETACH"
    assert not ask(s, OP_DETACH)[0], "DETACH without queue pairs"
    assert ask(s, OP_DETACH)[0] == EPERM, "a second DETACH"
    err, _, _ = attach(s)
    assert not err, f"ATTACH after DETACH: error({err})"
    print("detached")

elif case == "disconnect":
    s = connect()
    err, _, _ = attach(s)
    assert not err, f"ATTACH: error({err})"
    o = connect()
    before = status(o)["heap_used"]
    # A granule each, since a smaller one may land in a granule another client holds
    for _ in range(4):
        err, _ = heap_alloc(s, 2 << 20)
        assert not err, f"HEAP_ALLOC: error({err})"
    assert status(o)["heap_used"] > before
    s.close()
    for _ in range(100):
        if status(o)["heap_used"] == before:
            break
        time.sleep(0.1)
    else:
        raise SystemExit("the allocations outlived their client")
    print("released")
"""


def _behind_iommufd(cijoe, device):
    """
    Whether the upcie backend opens `device` on vfio-pci through an iommufd;
    XNVME_UPCIE_VFIO_MODE=type1 in the target's environment makes it use
    VFIO_TYPE1 even where an iommufd is available
    """

    err, _ = cijoe.run(
        "test -c /dev/iommu && test -d /dev/vfio/devices && test"
        f" \"$(basename $(readlink /sys/bus/pci/devices/{device['uri']}/driver))\" = vfio-pci"
        ' && test "${XNVME_UPCIE_VFIO_MODE:-}" != type1'
    )

    return not err


def _served_mapping(cijoe, device, be_opts, dmabuf_map):
    """
    Skip as _served() does; behind an iommufd, serve with 'xnvme homi serve
    --dmabuf-map `dmabuf_map`', so a dma-buf takes that path or fails, rather
    than the other where the one asked for fails. Return the homi id and
    whether the server maps that way.
    """

    homi_id = _served(cijoe, be_opts)
    if not _behind_iommufd(cijoe, device):
        return homi_id, False

    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"), dmabuf_map=dmabuf_map)

    return homi_id, True


def _run_client(cijoe, homi_id, case):
    script = base64.b64encode(_CLIENT_PY.encode()).decode()
    err, state = cijoe.run(
        f"echo {script} | base64 -d > /tmp/homi-upcie-ipc.py"
        f" && python3 /tmp/homi-upcie-ipc.py"
        f" {_sock(homi_id)} {case}"
    )
    assert not err, f"the {case} client failed: {state.output()!r}"

    return state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_attach(cijoe, device, be_opts, cli_args):
    """
    ATTACH of controller 0 passes the heap, names the controller STATUS lists
    first, and refuses a device index past the last
    """

    homi_id = _served(cijoe, be_opts)

    assert "attached" in _run_client(cijoe, homi_id, "attach")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_heap_alloc_and_free(cijoe, device, be_opts, cli_args):
    """
    HEAP_ALLOC honours the alignment, gives ranges inside the heap that do not
    overlap, refuses zero bytes and an alignment not a power of two; HEAP_FREE
    gives back what was taken and refuses a second free
    """

    homi_id = _served(cijoe, be_opts)

    assert "heap ok" in _run_client(cijoe, homi_id, "heap")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_dmabuf_at_an_iova_the_server_chooses(
    cijoe, device, be_opts, cli_args
):
    """
    DMA_MAP of a dma-buf with UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA registers it,
    describes it in the heap, and lists it in STATUS until DMA_UNMAP; a second DMA_UNMAP finds nothing. Host memory
    through udmabuf, so no GPU is needed, but dmabuf_import is where
    IOMMU_IOAS_MAP_FILE does not take the dma-buf. Behind an iommufd the server
    maps with dmabuf_import and iommu_map_pa only, --dmabuf-map map_pa.
    """

    homi_id, _ = _served_mapping(cijoe, device, be_opts, "map_pa")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    assert "dmabuf mapped" in _run_client(cijoe, homi_id, "dmabuf")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_dmabuf_reaches_every_controller(cijoe, device, be_opts, cli_args):
    """
    DMA_MAP of a dma-buf through controller 0 makes it reachable by every
    controller the server serves, at the addresses its description gives:
    STATUS counts it for each controller until DMA_UNMAP, and a read on an I/O
    queue of each controller whose namespace 1 reads with the NVM Read command
    lands in the dma-buf. The count fails without the registration through
    every controller even where the controllers share an IOMMU domain and the
    reads pass. Host memory through udmabuf, as above, mapped as above.
    """

    homi_id, _ = _served_mapping(cijoe, device, be_opts, "map_pa")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    out = _run_client(cijoe, homi_id, "dmabuf-every")
    if "one controller" in out:
        pytest.skip(reason="Requires a server of two controllers")
    assert "dmabuf-every read through" in out


def _dmabuf_readonly(cijoe, device, be_opts, dmabuf_map):
    homi_id, mapped = _served_mapping(cijoe, device, be_opts, dmabuf_map)
    if dmabuf_map == "map_file" and not mapped:
        pytest.skip(
            reason="IOMMU_IOAS_MAP_FILE requires the controllers behind an iommufd"
        )
    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    out = _run_client(cijoe, homi_id, "dmabuf-readonly")
    for reason in ("not enforced", "does not read", "not mapped"):
        if reason in out:
            pytest.skip(reason=f"dmabuf-readonly: {out.strip()}")
    assert "dmabuf-readonly left as it was" in out


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_dmabuf_for_reading_only_by_page_addresses(
    cijoe, device, be_opts, cli_args
):
    """
    DMA_MAP of a udmabuf with UPCIE_IPC_DMA_MAP_FLAG_READ and not _WRITE, which
    the server maps with dmabuf_import and iommu_map_pa, --dmabuf-map map_pa:
    a Read into it leaves it as it was
    """

    _dmabuf_readonly(cijoe, device, be_opts, "map_pa")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_dmabuf_for_reading_only_in_the_ioas(
    cijoe, device, be_opts, cli_args
):
    """
    As above, with the server mapping the udmabuf into the IOAS with
    IOMMU_IOAS_MAP_FILE, --dmabuf-map map_file
    """

    _dmabuf_readonly(cijoe, device, be_opts, "map_file")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_dmabuf_of_a_peers_memory_buffer(cijoe, device, be_opts, cli_args):
    """
    REGION_EXPORT of a controller's memory buffer gives a dma-buf, which DMA_MAP
    through controller 0 maps with IOMMU_IOAS_MAP_FILE, --dmabuf-map map_file,
    so no other path can stand in for it. Controller 0 then moves a block from
    LBA 8 to LBA 16 of its namespace 1 through the memory buffer, a transfer
    between two PCIe functions that touches no host memory on the way.
    """

    homi_id, mapped = _served_mapping(cijoe, device, be_opts, "map_file")
    if not mapped:
        pytest.skip(
            reason="IOMMU_IOAS_MAP_FILE requires the controllers behind an iommufd"
        )

    out = _run_client(cijoe, homi_id, "dmabuf-cmb")
    for reason in (
        "export unsupported",
        "no controller memory buffer",
        "does not read",
    ):
        if reason in out:
            pytest.skip(reason=f"dmabuf-cmb: {reason}")
    assert "dmabuf-cmb moved a block" in out


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_a_closed_client_gives_back_its_heap(
    cijoe, device, be_opts, cli_args
):
    """What a client allocated goes back to the heap when its connection closes"""

    homi_id = _served(cijoe, be_opts)

    assert "released" in _run_client(cijoe, homi_id, "disconnect")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_ctrlr(cijoe, device, be_opts, cli_args):
    """
    VERSION names the NVMe domain; CTRLR refuses a client that has not attached
    the controller, and otherwise answers with the base of an enabled
    controller; an NVMe op the domain does not have is refused with ENOSYS
    """

    homi_id = _served(cijoe, be_opts)

    assert "ctrlr" in _run_client(cijoe, homi_id, "ctrlr")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_doorbells_export(cijoe, device, be_opts, cli_args):
    """
    REGION_EXPORT of BAR0 gives a dma-buf of the doorbells, from SQ0TDBL to the
    end of the page holding the last allocated queue's CQ head doorbell, and
    refuses with EACCES the registers before it, a range past it, and another
    region
    """

    homi_id = _served(cijoe, be_opts)

    out = _run_client(cijoe, homi_id, "doorbells")
    if "doorbells unsupported" in out:
        pytest.skip(reason=f"The controller's BAR cannot be exported: {out.strip()}")
    assert "doorbells exported" in out


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_admin_cmd(cijoe, device, be_opts, cli_args):
    """
    ADMIN_CMD runs Identify into a buffer the client allocated from the heap
    and addressed through the heap's description, and Get Features without a
    buffer; the commands that create or delete I/O queues, Doorbell Buffer
    Config and Asynchronous Event Request are refused with EPERM
    """

    homi_id = _served(cijoe, be_opts)

    assert "admin vid" in _run_client(cijoe, homi_id, "admin")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_qpair_alloc_and_free(cijoe, device, be_opts, cli_args):
    """
    QPAIR_ALLOC creates queue pairs with distinct qids and queues in the heap,
    counted in STATUS, and refuses a depth below 2; QPAIR_FREE refuses another
    client's qid and a second free
    """

    homi_id = _served(cijoe, be_opts)

    assert "qpairs" in _run_client(cijoe, homi_id, "qpair")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_qpair_placed_in_heap_allocations(
    cijoe, device, be_opts, cli_args
):
    """
    QPAIR_ALLOC places the SQ and the CQ each in a heap allocation the client
    names by region handle, and the controller fetches from and completes into
    them; it refuses a heap queue at an offset and flags that are not zero
    """

    homi_id = _served(cijoe, be_opts)

    assert "placed qid" in _run_client(cijoe, homi_id, "placed")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_device_reset(cijoe, device, be_opts, cli_args):
    """
    DEVICE_RESET is refused with EBUSY while another client is attached; with
    the client alone, the controller is reset, the client is sent
    CTRLR_RESET before the reply, QPAIR_FREE gives back the queue pair the
    reset deleted, and a new queue pair reads
    """

    homi_id = _served(cijoe, be_opts)

    assert "reset generation" in _run_client(cijoe, homi_id, "reset")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_detach_waits_for_the_qpairs(cijoe, device, be_opts, cli_args):
    """
    DETACH is refused with EBUSY while the client holds a queue pair on the
    controller and the client stays attached; after QPAIR_FREE it detaches, a
    second DETACH is refused with EPERM, and the client can attach again
    """

    homi_id = _served(cijoe, be_opts)

    assert "detached" in _run_client(cijoe, homi_id, "detach")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_nvme_a_closed_client_gives_back_its_qpairs(
    cijoe, device, be_opts, cli_args
):
    """
    The queue pairs of a client whose connection closes are deleted on the
    controller, and their heap memory and qids are free for the next client
    """

    homi_id = _served(cijoe, be_opts)

    assert "released qid" in _run_client(cijoe, homi_id, "release")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_client_takes_an_asynchronous_event(cijoe, device, be_opts, cli_args):
    """
    A client of libxnvme sets the Temperature Threshold below the Composite
    Temperature and takes the controller's SMART / Health event, with its log
    page, from the descriptor of xnvme_dev_event_fd() and xnvme_dev_event_get();
    the threshold is restored
    """

    homi_id = _served(cijoe, be_opts)

    err, state = cijoe.run(
        f"xnvme test dev-event temperature {device['uri']} --be {be_opts['be']}"
        f" --homi-id {homi_id}"
    )
    assert not err, state.output()


def _bound(cijoe, sysfs):
    err, state = cijoe.run(f"readlink {sysfs}/driver")

    return not err and state.output().strip().endswith("/vfio-pci")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_client_takes_the_removal(cijoe, device, be_opts, cli_args):
    """
    Unbinding the device from vfio-pci while xnvme homi serve serves it
    completes, as the server closes the device at the kernel's request, and a
    client of libxnvme takes XNVME_DEV_EVENT_REMOVED. The device is bound to
    vfio-pci again, and the server stopped, for the next testcase to start one
    with the device
    """

    homi_id = _served(cijoe, be_opts)
    uri = device["uri"]
    sysfs = f"/sys/bus/pci/devices/{uri}"
    if not _bound(cijoe, sysfs):
        pytest.skip(reason="The removal is the request interrupt of vfio-pci")

    out = f"/tmp/dev-event-removed-{homi_id}.out"
    cijoe.run(f"rm -f {out}")
    cijoe.run(
        f"setsid sh -c 'xnvme test dev-event removed {uri} --be {be_opts['be']}"
        f" --homi-id {homi_id}; echo rc=$?' < /dev/null > {out} 2>&1 &"
    )
    for _ in range(30):
        if not cijoe.run(f"grep -q 'waiting for the removal' {out}")[0]:
            break
        sleep(1)

    # In the background, as the write blocks until the server closes the device
    cijoe.run(
        f"setsid sh -c 'echo {uri} > /sys/bus/pci/drivers/vfio-pci/unbind'"
        " < /dev/null > /dev/null 2>&1 &"
    )
    unbound = False
    try:
        for _ in range(30):
            if cijoe.run(f"test -e {sysfs}/driver")[0]:
                unbound = True
                break
            sleep(1)
        for _ in range(10):
            if not cijoe.run(f"grep -q '^rc=' {out}")[0]:
                break
            sleep(1)
    finally:
        # A server still holding the device lets a blocked unbind finish
        HomiServer.stop(cijoe)
        if not _bound(cijoe, sysfs):
            cijoe.run(f"echo {uri} > /sys/bus/pci/drivers/vfio-pci/bind")

    _, state = cijoe.run(f"cat {out}")
    output = state.output()
    assert unbound, "the unbind did not complete while the server held the device"
    assert "event: kind(2)" in output and "rc=0" in output, output
    assert _bound(cijoe, sysfs), "the device was not bound to vfio-pci again"


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_client_submits_nothing_once_the_server_is_gone(
    cijoe, device, be_opts, cli_args
):
    """
    A client of libxnvme whose server stops returns -ENXIO for a read on a queue
    and on the sync path, rather than writing the doorbells of a controller the
    server no longer holds, and xnvme_buf_unregister() of a buffer it
    registered succeeds. The device fixture starts a fresh server afterwards.
    """

    homi_id = _served(cijoe, be_opts)
    uri = device["uri"]

    out = f"/tmp/dev-event-server-gone-{homi_id}.out"
    cijoe.run(f"rm -f {out}")
    cijoe.run(
        f"setsid sh -c 'xnvme test dev-event server-gone {uri} --be {be_opts['be']}"
        f" --homi-id {homi_id}; echo rc=$?' < /dev/null > {out} 2>&1 &"
    )
    for _ in range(30):
        if not cijoe.run(f"grep -q 'waiting for the server to go' {out}")[0]:
            break
        sleep(1)

    HomiServer.stop(cijoe)

    for _ in range(30):
        if not cijoe.run(f"grep -q '^rc=' {out}")[0]:
            break
        sleep(1)

    _, state = cijoe.run(f"cat {out}")
    output = state.output()
    assert "the server went" in output and "rc=0" in output, output


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_client_reconnects_once_a_server_returns(
    cijoe, device, be_opts, cli_args
):
    """
    A client of libxnvme whose server stops closes the device, and in the same
    process opens it again once a new server serves it, then reads on the sync
    path and on a queue
    """

    homi_id = _served(cijoe, be_opts)
    uri = device["uri"]

    def wait_for(pattern):
        for _ in range(60):
            if not cijoe.run(f"grep -q '{pattern}' {out}")[0]:
                return
            sleep(1)

    out = f"/tmp/dev-event-reconnect-{homi_id}.out"
    cijoe.run(f"rm -f {out}")
    cijoe.run(
        f"setsid sh -c 'xnvme test dev-event reconnect {uri} --be {be_opts['be']}"
        f" --homi-id {homi_id}; echo rc=$?' < /dev/null > {out} 2>&1 &"
    )
    wait_for("waiting for the server to go")
    HomiServer.stop(cijoe)
    wait_for("waiting for the server to come back")
    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"))
    wait_for("^rc=")

    _, state = cijoe.run(f"cat {out}")
    output = state.output()
    assert "reads after reconnecting complete" in output and "rc=0" in output, output


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_client_of_libxnvme(cijoe, device, be_opts, cli_args):
    """
    A client of libxnvme opens the controller, identifies it and reads a block
    over the uPCIe device server protocol
    """

    homi_id = _served(cijoe, be_opts)

    err, _ = _lblk_read(cijoe, device, be_opts, homi_id, timeout=60)
    assert not err, "a client of libxnvme could not read a block"
