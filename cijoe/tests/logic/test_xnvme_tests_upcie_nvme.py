"""
The NVMe driver of the upcie backend on a controller, driven by 'xnvme test
upcie-nvme' without xnvme_dev_open(). The controller is on vfio-pci or
uio_pci_generic, whichever 'xnvme driver' bound it to, so the guests with and
without an IOMMU cover both.
"""

import pytest

from ..conftest import get_homi_id, xnvme_parametrize


def _upcie_nvme(cijoe, device, be_opts, sub):
    if be_opts["be"] != "upcie":
        pytest.skip(reason="The test drives the NVMe driver of the upcie backend")
    if get_homi_id():
        pytest.skip(reason="A homi server holds the controller")

    err, state = cijoe.run(
        f"xnvme test upcie-nvme {sub} {device['uri']} --dev-nsid {device['nsid']}"
    )
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_nvme_rebuild(cijoe, device, be_opts, cli_args):
    """A queue pair rebuilt from the controller's base over second mappings"""

    _upcie_nvme(cijoe, device, be_opts, "rebuild")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_nvme_cq_iova(cijoe, device, be_opts, cli_args):
    """An I/O queue pair whose completion queue is at a caller-supplied address"""

    _upcie_nvme(cijoe, device, be_opts, "cq-iova")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_nvme_nqueues(cijoe, device, be_opts, cli_args):
    """I/O queue pairs up to the controller's allocation, then -ENOMEM"""

    _upcie_nvme(cijoe, device, be_opts, "nqueues")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_upcie_nvme_read_offset(cijoe, device, be_opts, cli_args):
    """Reads into buffers at sub-page offsets"""

    _upcie_nvme(cijoe, device, be_opts, "read-offset")
