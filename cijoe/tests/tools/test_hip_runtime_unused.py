"""
A process of upcie or io_uring_dmabuf that uses host memory only does not initialize
the HIP runtime

The HIP runtime initializes on its first call, which opens /dev/kfd and creates a KFD
process for the calling process. The tests trace the opens of an xnvme command and
fail when it opened /dev/kfd.
"""

import pytest

from ..conftest import xnvme_parametrize

TRACE = "/tmp/xnvme-hip-runtime-unused.strace"


def _opens_kfd(cijoe, be_opts, be, cmd):
    """Run cmd under strace, and return whether it opened /dev/kfd"""

    if be_opts["be"] != be:
        pytest.skip(reason=f"Written for {be}")

    err, _ = cijoe.run("test -c /dev/kfd")
    if err:
        pytest.skip(reason="Requires /dev/kfd, which a GPU of the HIP runtime provides")

    err, _ = cijoe.run("command -v strace")
    if err:
        pytest.skip(reason="Requires strace")

    err, state = cijoe.run(f"strace -f -qq -e trace=openat -o {TRACE} {cmd}")
    assert not err, state.output()

    err, _ = cijoe.run(f"grep -F '\"/dev/kfd\"' {TRACE}")

    return not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_hip_runtime_unused_by_info(cijoe, device, be_opts, cli_args):
    """'xnvme info' fills, copies and clears buffers of host memory"""

    assert not _opens_kfd(cijoe, be_opts, "upcie", f"xnvme info {cli_args}")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_hip_runtime_unused_by_udmabuf(cijoe, device, be_opts, cli_args):
    """A dma-buf of host memory that udmabuf exports, registered and read into"""

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    cmd = f"xnvme test dmabuf-udmabuf many {cli_args}"
    assert not _opens_kfd(cijoe, be_opts, "upcie", cmd)


@xnvme_parametrize(labels=["dmabuf"], opts=["be"])
def test_hip_runtime_unused_by_udmabuf_io_uring(cijoe, device, be_opts, cli_args):
    """A dma-buf of host memory that udmabuf exports, registered and read into on a queue"""

    err, _ = cijoe.run("test -c /dev/udmabuf")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf")

    cmd = f"xnvme test dmabuf-udmabuf untranslated {cli_args} --direct 1"
    assert not _opens_kfd(cijoe, be_opts, "io_uring_dmabuf", cmd)
