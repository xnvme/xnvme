import pytest

from ..conftest import get_osname, xnvme_parametrize


@xnvme_parametrize(labels=["dev"], opts=["be", "admin"])
def test_dev_event_none(cijoe, device, be_opts, cli_args):
    """
    xnvme_dev_event_get() returns -EAGAIN once the events that wait are taken on
    upcie, upcie-cuda and upcie-hip, and -ENOSYS on a backend without events
    """

    if get_osname() != "linux":
        pytest.skip(reason="The test program is built on Linux")

    err, state = cijoe.run(f"xnvme test dev-event none {cli_args}")
    assert not err, state.output()
