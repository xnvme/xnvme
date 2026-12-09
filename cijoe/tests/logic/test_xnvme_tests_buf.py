import pytest

from ..conftest import xnvme_parametrize


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_alloc_free(cijoe, device, be_opts, cli_args):
    # count=27 caps the largest allocation at 1<<26 (64MB). On FreeBSD a single
    # DMA buffer cannot exceed one contigmem buffer, which the CI sizes at 64MB
    # (CONTIGMEM_BUFSZ in conftest.py); the test only exercises functionality,
    # not allocation limits, so keep it at/under that ceiling.
    err, _ = cijoe.run(f"xnvme test buf buf_alloc_free {cli_args} --count 27")
    assert not err


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_alloc_fill(cijoe, device, be_opts, cli_args):
    """The heap holds as many buffers of 4 KiB beside a larger buffer as without it

    upcie only: its heap has a fixed size, 32 MiB here unless a HOMI server's heap is
    used. Other backends would allocate until the host is out of memory.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Only upcie has a heap of a fixed size")

    err, _ = cijoe.run(
        f"xnvme test buf buf_alloc_fill {cli_args} --host-heap-size 33554432"
    )
    assert not err


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_vtophys(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test buf buf_vtophys {cli_args}")
    assert not err


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_props(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test buf buf_props {cli_args}")
    assert not err


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_helpers(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test buf buf_helpers {cli_args}")
    assert not err


@xnvme_parametrize(["dev"], opts=["be"])
def test_buf_virt_alloc_free(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test buf buf_virt_alloc_free {cli_args} --count 28")
    assert not err


@xnvme_parametrize(["dev"], opts=["be", "mem"])
def test_buf_alloc_free_threads(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test buf buf_alloc_free_threads {cli_args} --count 5000")
    assert not err
