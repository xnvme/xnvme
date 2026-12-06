import pytest

from ..conftest import get_homi_id, xnvme_parametrize


def _skip_unless_placing(be_opts):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="Placing a queue is implemented by upcie alone")
    if get_homi_id():
        pytest.skip(
            reason="A served controller places no queue yet; it returns -ENOTSUP"
        )


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_info_create(cijoe, device, be_opts, cli_args):
    """Queue pairs created in memory the caller provides, without I/O"""

    _skip_unless_placing(be_opts)

    err, state = cijoe.run(f"xnvme test queue-info create {cli_args}")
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
