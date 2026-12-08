import pytest

from ..conftest import get_homi_id, xnvme_parametrize


def _skip_unless_placing(be_opts):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="Placing a queue is implemented by upcie alone")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_owner(cijoe, device, be_opts, cli_args):
    """
    A controller opened with homi_owner takes an admin command and a read on its
    sync queue, and returns -ENOTSUP for a queue and for memory to register
    """

    _skip_unless_placing(be_opts)
    if get_homi_id():
        pytest.skip(reason="The owner opens the controller that the homi server holds")

    err, state = cijoe.run(f"xnvme test queue-info owner {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_homi_id(cijoe, device, be_opts, cli_args):
    """A device opened for another server than the process's runtime returns -EINVAL"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info homi-id {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_create(cijoe, device, be_opts, cli_args):
    """External queues, described by xnvme_queue_get_info() and read through by the test"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info create {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_doorbells(cijoe, device, be_opts, cli_args):
    """The page of doorbells of an external queue, registered with each GPU runtime"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info doorbells {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_mirror(cijoe, device, be_opts, cli_args):
    """Reads through a queue whose completions a thread of the test copies to the CPU's copy"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info mirror {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_placed(cijoe, device, be_opts, cli_args):
    """Reads through a queue whose submission and completion queues the test placed"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info placed {cli_args}")
    assert not err, state.output()
