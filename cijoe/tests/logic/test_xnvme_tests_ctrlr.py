from ..conftest import xnvme_parametrize


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_gfeat_nqueues(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test ctrlr gfeat-nqueues {cli_args}")
    assert not err


@xnvme_parametrize(labels=["dev"], opts=["be", "sync"])
def test_mdts(cijoe, device, be_opts, cli_args):
    """A caller's opts.spdk_fabrics does not cap mdts_nbytes"""

    err, state = cijoe.run(f"xnvme test ctrlr mdts {cli_args}")
    assert not err, state.output()
