from ..conftest import xnvme_parametrize


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_open_dev_twice(cijoe, device, be_opts, cli_args):
    # We are repurposing "xnvme test dual-be idfy-cmp" to verify that opening the same
    # device twice with the same backend works.
    err, _ = cijoe.run(
        f"xnvme test dual-be idfy-cmp {device['uri']} --be {be_opts['be']} --alt-be {be_opts['be']} --dev-nsid {device['nsid']}"
    )
    assert not err
