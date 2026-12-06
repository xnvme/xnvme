import pytest

from ..conftest import get_homi_id, xnvme_parametrize


def _skip_unless_external(be_opts):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="External queues are implemented by upcie alone")
    if get_homi_id():
        pytest.skip(
            reason="A served controller creates no external queue; it returns -ENOTSUP"
        )


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_aisio_find(cijoe, device, be_opts, cli_args):
    """Completions found by command identifier, in the reverse order of submission"""

    _skip_unless_external(be_opts)

    err, state = cijoe.run(f"xnvme test aisio find {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_aisio_group(cijoe, device, be_opts, cli_args):
    """Reads submitted and reaped from threads standing in for those of a kernel"""

    _skip_unless_external(be_opts)

    err, state = cijoe.run(f"xnvme test aisio group {cli_args}")
    assert not err, state.output()
