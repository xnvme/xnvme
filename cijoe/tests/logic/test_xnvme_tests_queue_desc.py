import pytest

from ..conftest import xnvme_parametrize


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_desc_create(cijoe, device, be_opts, cli_args):
    """Queue pairs created in memory the caller provides, without I/O"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="xnvme_queue_desc_create() is implemented by upcie alone")

    err, state = cijoe.run(f"xnvme test queue-desc create {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_queue_desc_mirror(cijoe, device, be_opts, cli_args):
    """Reads through a queue whose completions a thread of the test copies to the CPU's copy"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="xnvme_queue_init_mirrored() is implemented by upcie alone")

    err, state = cijoe.run(f"xnvme test queue-desc mirror {cli_args}")
    assert not err, state.output()
