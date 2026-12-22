import pytest

from ..conftest import get_homi_id, skip_if_gpu_doorbells_unsupported, xnvme_parametrize


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
@pytest.mark.parametrize("write", [False, True])
def test_hip_gpu_queue(cijoe, device, be_opts, cli_args, write):
    """A HIP kernel reads on a GPU-resident queue, after writing a pattern with
    'write', over enough rounds to wrap the queues, and the data matches CPU
    reads and the pattern"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        f"{' --write' if write else ''} --rounds 8"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "OK: 8 round(s)" in state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_hip_gpu_queue_error_reaches_its_thread(cijoe, device, be_opts, cli_args):
    """The command of thread 40 reads past the end of the namespace, which the
    controller may complete before the others, and thread 40, and no other,
    gets the error"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        " --fail-at 40 --rounds 4"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "OK: 4 round(s)" in state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_hip_gpu_queue_status_carries_its_type(cijoe, device, be_opts, cli_args):
    """The command of thread 5 is a Compare with data that differs from the
    block, and thread 5 gets the Status Code Type of the Compare Failure along
    with its Status Code"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        " --fail-at 5 --fail-with compare"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    if err and "the controller does not support Compare" in state.output():
        pytest.skip(reason="The controller does not support Compare")
    assert not err, state.output()
    assert "OK: 1 round(s)" in state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
@pytest.mark.parametrize("write", [False, True])
def test_hip_gpu_queue_sq_hostmem(cijoe, device, be_opts, cli_args, write):
    """With --sq-hostmem, the Submission Queue is in host memory, and the reads
    match, after writing a pattern with 'write'"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        f" --sq-hostmem{' --write' if write else ''} --rounds 8"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "OK: 8 round(s)" in state.output()
