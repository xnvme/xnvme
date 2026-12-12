import pytest

from ..conftest import xnvme_parametrize


def _skip_unless_placing(be_opts):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="Placing a queue is implemented by upcie alone")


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
