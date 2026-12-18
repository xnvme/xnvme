import pytest

from ..conftest import get_homi_id, xnvme_parametrize


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
@pytest.mark.parametrize("sq_hostmem", [False, True])
@pytest.mark.parametrize("write", [False, True])
def test_hip_gpu_queue(cijoe, device, be_opts, cli_args, sq_hostmem, write):
    """A HIP kernel reads on a GPU-resident queue, after writing a pattern with
    'write', over enough rounds to wrap the queues, and the data matches CPU
    reads and the pattern"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        f"{' --sq-hostmem' if sq_hostmem else ''}"
        f"{' --write' if write else ''} --rounds 8"
    )
    assert not err
    assert "OK: 8 round(s)" in state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_hip_gpu_queue_error_reaches_its_thread(cijoe, device, be_opts, cli_args):
    """The command of thread 40 reads past the end of the namespace, which the
    controller may complete before the others, and thread 40, and no other,
    gets the error"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        " --fail-at 40 --rounds 4"
    )
    assert not err, state.output()
    assert "OK: 4 round(s)" in state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_hip_gpu_queue_relay(cijoe, device, be_opts, cli_args):
    """With --relay, xnvme_hip_queue_create() starts the host thread that writes
    the doorbells, and the reads match"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="The example opens the device with --be upcie-hip")

    homi_id = get_homi_id()
    err, state = cijoe.run(
        f"xnvme example hip {device['uri']} {homi_id if homi_id else ''}"
        " --relay --rounds 8"
    )
    assert not err, state.output()
    assert "doorbells: relayed by a host thread" in state.output()
    assert "OK: 8 round(s)" in state.output()
