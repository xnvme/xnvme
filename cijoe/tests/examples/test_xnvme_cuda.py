import pytest

from ..conftest import get_homi_id, xnvme_parametrize


@xnvme_parametrize(labels=["pcie"], opts=["be"])
@pytest.mark.parametrize("fail_at", [None, 5, 40, 63])
@pytest.mark.parametrize("rounds", [1, 8])
@pytest.mark.parametrize("sq_hostmem", [False, True])
def test_cuda_gpu_queue(cijoe, device, be_opts, cli_args, fail_at, rounds, sq_hostmem):
    """With --fail-at k, the read of thread k is past the end of the namespace,
    which the controller may complete before the others, and thread k, and no
    other, gets the error. With --rounds 8 the batches wrap the queues"""

    if be_opts["be"] != "upcie-cuda":
        pytest.skip(reason="The example opens the device with --be upcie-cuda")

    homi_id = get_homi_id()
    args = [device["uri"]]
    if homi_id:
        args.append(str(homi_id))
    if fail_at is not None:
        args.append(f"--fail-at {fail_at}")
    args.append(f"--rounds {rounds}")
    if sq_hostmem:
        args.append("--sq-hostmem")

    err, state = cijoe.run(f"xnvme example cuda {' '.join(args)}")
    assert not err, state.output()
    assert f"OK: {rounds} round(s) of 64 GPU-submitted NVMe reads completed" in (
        state.output()
    )


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_cuda_gpu_queue_compare(cijoe, device, be_opts, cli_args):
    """With --fail-with compare, thread 5 submits a Compare that fails with Status
    Code Type 2h and Status Code 85h, and thread 5, and no other, gets that
    status"""

    if be_opts["be"] != "upcie-cuda":
        pytest.skip(reason="The example opens the device with --be upcie-cuda")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        f"xnvme example cuda {device['uri']} {homi_id if homi_id else ''}"
        " --fail-at 5 --fail-with compare"
    )
    if err and "the controller does not support Compare" in state.output():
        pytest.skip(reason="The controller does not support Compare")
    assert not err, state.output()
    assert "OK: 1 round(s)" in state.output()
