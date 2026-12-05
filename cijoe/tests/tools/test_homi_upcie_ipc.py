"""
A homi server listens for clients of the uPCIe device server protocol beside
nvme_cplane, at /tmp/xnvme-homi-<id>-upcie.sock, serving the same controllers
in the same order from the same heap. The client here is written from the
message layouts in uPCIe's upcie_ipc_msg.h, so these cases also check the
server against the protocol rather than against uPCIe's own client.
"""

import base64

import pytest

from ..conftest import xnvme_parametrize
from .test_homi import _served, _sock


def _ipc_sock(homi_id):
    return f"/tmp/xnvme-homi-{homi_id}-upcie.sock"


_CLIENT_PY = r"""
import fcntl, mmap, os, socket, struct, sys, time

ipc_path, cplane_path, case = sys.argv[1], sys.argv[2], sys.argv[3]

HDR = struct.Struct("<HHIIIII Q")  # msg_id, op, nbytes, flags, error, dev_index, nfds
OP_VERSION, OP_REGION_INFO, OP_DMA_MAP, OP_DMA_UNMAP = 1, 3, 5, 6
OP_ATTACH, OP_HEAP_ALLOC, OP_HEAP_FREE, OP_STATUS = 7, 8, 9, 11
DMA_MAP_RW_DMABUF_ANY_IOVA = 0x1 | 0x2 | 0x4 | 0x8
DMA_MAP_NO_DESC = 0xFFFFFFFFFFFFFFFF
MAP_KIND_DMABUF = 4
TYPE_REPLY, FLAG_ERROR = 0x1, 0x20
ASPACE_NONE, ASPACE_IOMMUFD, ASPACE_TYPE1 = 1, 2, 3
ENODEV, EINVAL, ENOENT = 19, 22, 2

msg_id = 0


def ask(s, op, body=b"", dev=0, fds=()):
    global msg_id
    msg_id += 1
    msg = HDR.pack(msg_id, op, HDR.size + len(body), 0, 0, dev, len(fds), 0) + body
    if fds:
        socket.send_fds(s, [msg], list(fds))
    else:
        s.sendall(msg)
    data, fds, _, _ = socket.recv_fds(s, 65536, 8)
    if len(data) < HDR.size:
        raise SystemExit(f"op({op}): a reply of {len(data)} bytes")
    rid, rop, nbytes, flags, error, _, nfds, _ = HDR.unpack_from(data)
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
    return s


def attach(s, dev=0):
    err, rep, fds = ask(s, OP_ATTACH, bytes(40), dev)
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


def heap_alloc(s, nbytes, align=0):
    err, rep, _ = ask(s, OP_HEAP_ALLOC, struct.pack("<QQQQ", nbytes, align, 0, 0))
    return err, (struct.unpack_from("<Q", rep, 16)[0] if not err else None)


def heap_free(s, offset):
    err, _, _ = ask(s, OP_HEAP_FREE, struct.pack("<QQQQ", 0, 0, offset, 0))
    return err


def status(s):
    err, rep, _ = ask(s, OP_STATUS)
    assert not err, f"STATUS: error({err})"
    nbytes, _, hdr_n, dev_n, as_n, map_n, cl_n, ndevs, nas, nmaps, ncl = struct.unpack_from(
        "<IIHHHHHHHHH", rep
    )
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
    return {"devs": devs, "heap_used": heap_used, "nclients": ncl, "dmabufs": dmabufs}


def cplane_heap():
    # nvme_cplane INIT_CONNECTION of controller 0; the reply passes the heap first
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.settimeout(10)
    s.connect(cplane_path)
    m = bytearray(104)
    m[0:24] = struct.pack("<IIiIII", 1, 2, 0, 0, 0, 0)
    s.sendall(bytes(m))
    data, fds, _, _ = socket.recv_fds(s, 104, 8)
    assert struct.unpack_from("<i", data, 8)[0] == 0, "nvme_cplane INIT_CONNECTION failed"
    st = os.fstat(fds[0])
    for fd in fds:
        os.close(fd)
    return s, st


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

    c, cheap = cplane_heap()
    assert (heap.st_dev, heap.st_ino) == (cheap.st_dev, cheap.st_ino), "two heaps"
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


def _run_client(cijoe, homi_id, case):
    script = base64.b64encode(_CLIENT_PY.encode()).decode()
    err, state = cijoe.run(
        f"echo {script} | base64 -d > /tmp/homi-upcie-ipc.py"
        f" && python3 /tmp/homi-upcie-ipc.py"
        f" {_ipc_sock(homi_id)} {_sock(homi_id)} {case}"
    )
    assert not err, f"the {case} client failed: {state.output()!r}"

    return state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_attach_shares_the_cplane_heap(cijoe, device, be_opts, cli_args):
    """
    ATTACH of controller 0 passes the heap that nvme_cplane passes, names the
    controller STATUS lists first, and refuses a device index past the last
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
    DMA_MAP of a dma-buf with UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA registers it as
    nvme_cplane's REGISTER_MEM does, describes it in the heap, and lists it in
    STATUS until DMA_UNMAP; a second DMA_UNMAP finds nothing. Host memory
    through udmabuf, so no GPU is needed, but dmabuf_import is where
    IOMMU_IOAS_MAP_FILE does not take the dma-buf.
    """

    homi_id = _served(cijoe, be_opts)

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    assert "dmabuf mapped" in _run_client(cijoe, homi_id, "dmabuf")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_ipc_a_closed_client_gives_back_its_heap(
    cijoe, device, be_opts, cli_args
):
    """What a client allocated goes back to the heap when its connection closes"""

    homi_id = _served(cijoe, be_opts)

    assert "released" in _run_client(cijoe, homi_id, "disconnect")
