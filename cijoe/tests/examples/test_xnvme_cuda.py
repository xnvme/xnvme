import pytest

from ..conftest import get_homi_id, xnvme_parametrize


def _skip_without_cuda(cijoe, be_opts, example):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="libxnvme-cuda places queues on upcie alone")
    if get_homi_id():
        pytest.skip(
            reason="A served controller places no queue yet; it returns -ENOTSUP"
        )
    err, _ = cijoe.run(f"xnvme example {example} --help")
    if err:
        pytest.skip(reason="xNVMe was built without libxnvme-cuda")
    err, _ = cijoe.run("nvidia-smi -L")
    if err:
        pytest.skip(reason="No GPU on the nvidia driver")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_cuda_initiated(cijoe, device, be_opts, cli_args):
    """A CUDA kernel reads into VRAM on a queue pair in VRAM"""

    _skip_without_cuda(cijoe, be_opts, "cuda-initiated")

    err, state = cijoe.run(f"xnvme example cuda-initiated {device['uri']}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_cuda_assisted(cijoe, device, be_opts, cli_args):
    """The CPU reads into VRAM on a queue whose completion queue is in VRAM"""

    _skip_without_cuda(cijoe, be_opts, "cuda-assisted")

    err, state = cijoe.run(f"xnvme example cuda-assisted {device['uri']}")
    assert not err, state.output()
