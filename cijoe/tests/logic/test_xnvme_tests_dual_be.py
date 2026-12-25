import pytest

from ..conftest import (
    cijoe_config_get_all_devices,
    get_homi_id,
    skip_if_gpu_doorbells_unsupported,
    xnvme_parametrize,
)


def get_alt_be(be: str, device):
    """The backend to compare 'be' with on 'device': upcie and its GPU backend"""
    if be == "upcie":
        return "upcie-hip" if "hip" in device["labels"] else "upcie-cuda"
    elif be in ("upcie-cuda", "upcie-hip"):
        return "upcie"
    else:
        return None


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_open_dev_twice(cijoe, device, be_opts, cli_args):
    # We are repurposing "xnvme test dual-be idfy-cmp" to verify that opening the same
    # device twice with the same backend works.
    err, _ = cijoe.run(
        f"xnvme test dual-be idfy-cmp {device['uri']} --be {be_opts['be']} --alt-be {be_opts['be']} --dev-nsid {device['nsid']}"
    )
    assert not err


def dual_be(cijoe, device, be_opts, cmd):
    """Run 'xnvme test dual-be <cmd>' with the backend and its alternate"""
    alt_be = get_alt_be(be_opts["be"], device)
    if not alt_be:
        pytest.skip(reason=f"[be={be_opts['be']}] does not have an alternate backend")
    err, _ = cijoe.run(
        f"xnvme test dual-be {cmd} {device['uri']} --be {be_opts['be']} --alt-be {alt_be} --dev-nsid {device['nsid']}"
    )
    assert not err


@xnvme_parametrize(labels=["dev", "cuda"], opts=["be"])
def test_io_cmp(cijoe, device, be_opts, cli_args):
    dual_be(cijoe, device, be_opts, "io-cmp")


@xnvme_parametrize(labels=["dev", "cuda"], opts=["be"])
def test_idfy_cmp(cijoe, device, be_opts, cli_args):
    dual_be(cijoe, device, be_opts, "idfy-cmp")


@xnvme_parametrize(labels=["dev", "hip"], opts=["be"])
def test_io_cmp_hip(cijoe, device, be_opts, cli_args):
    dual_be(cijoe, device, be_opts, "io-cmp")


@xnvme_parametrize(labels=["dev", "hip"], opts=["be"])
def test_idfy_cmp_hip(cijoe, device, be_opts, cli_args):
    dual_be(cijoe, device, be_opts, "idfy-cmp")


@xnvme_parametrize(labels=["dev", "hip"], opts=["be"])
def test_hip_queue_deleted_at_close(cijoe, device, be_opts, cli_args):
    """Closing the last upcie-hip device of a controller that an upcie device keeps
    open deletes the GPU-issued queues that were not destroyed"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Keeps the controller open with --be upcie")
    if get_homi_id():
        pytest.skip(
            reason="A HOMI server deletes the queues of a client that disconnects"
        )

    err, state = cijoe.run(
        f"xnvme test dual-be hip-queue-close {device['uri']} --be upcie"
        f" --alt-be upcie-hip --dev-nsid {device['nsid']}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "PASS: closing --alt-be deleted" in state.output()


@xnvme_parametrize(labels=["dev", "hip"], opts=["be"])
def test_hip_queue_memory_kept_when_delete_fails(cijoe, device, be_opts, cli_args):
    """A GPU-issued queue whose deletion fails keeps its memory after the last
    upcie-hip device closes"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Deletes the queue through --be upcie")
    if get_homi_id():
        pytest.skip(reason="Deletes the queue at the controller, which a server owns")

    err, state = cijoe.run(
        f"xnvme test dual-be hip-queue-lost {device['uri']} --be upcie"
        f" --alt-be upcie-hip --dev-nsid {device['nsid']}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "PASS: the CQ of qid" in state.output()


@xnvme_parametrize(labels=["dev", "hip"], opts=["be"])
def test_hip_doorbells_per_controller(cijoe, device, be_opts, cli_args):
    """Closing a controller that upcie opened, while an upcie-hip device of another
    controller keeps the upcie-hip runtime, releases the doorbells of its GPU-issued
    queues"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Opens the controllers with --be upcie")

    others = sorted(
        {
            other["uri"]
            for other in cijoe_config_get_all_devices(["hip"])
            if other["uri"] != device["uri"] and other["uri"].count(":") == 2
        }
    )
    if not others:
        pytest.skip(reason="Needs a second PCIe controller labelled 'hip'")

    homi = f" --homi-id {get_homi_id()}" if get_homi_id() else ""
    err, state = cijoe.run(
        f"xnvme test dual-be hip-doorbells {device['uri']} --be upcie"
        f" --alt-be upcie-hip --alt-uri {','.join(others)}"
        f" --dev-nsid {device['nsid']}{homi}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()
    assert "PASS:" in state.output()
