"""
qublk exits with an error for the backends of GPU runtimes, see is_gpu_be() in
qublk_session.py. A qublk test-case parametrized with such a backend checks for that error in
place of its own body.
"""

import pytest

from .qublk_session import is_gpu_be, reject_at_setup


@pytest.hookimpl(tryfirst=True)
def pytest_pyfunc_call(pyfuncitem):
    """Check that 'xnvme qublk serve' fails on a GPU backend; run any other test-case as is"""

    if not pyfuncitem.module.__name__.rsplit(".", 1)[-1].startswith("test_qublk"):
        return None

    be_opts = pyfuncitem.funcargs.get("be_opts")
    if not be_opts or not is_gpu_be(be_opts["be"]):
        return None

    reject_at_setup(
        pyfuncitem.funcargs["cijoe"],
        pyfuncitem.funcargs["device"],
        be_opts,
        "allocates GPU memory",
    )

    return True
