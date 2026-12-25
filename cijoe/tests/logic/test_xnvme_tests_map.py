import re

import pytest

from ..conftest import get_homi_id, xnvme_parametrize

# The memory interfaces that register host memory of the caller's
REGISTERS_HOST_MEMORY = (
    "hugepage",
    "io_uring_dmabuf",
    "libvfn",
    "posix",
    "rdma",
    "spdk",
    "upcie",
    "windows",
)


def has_iommu_group(cijoe, device):
    # The driver does not tell, as vfio-pci in no-IOMMU mode is bound like
    # vfio-pci with one
    uri = device["uri"]
    err, _ = cijoe.run(f"test -e /sys/bus/pci/devices/{uri}/iommu_group")
    return not err


def skip_unless_registers_host_memory(cijoe, device, be_opts):
    if be_opts["mem"] not in REGISTERS_HOST_MEMORY:
        pytest.skip(reason="Backend does not register host memory")

    # Unless an IOMMU addresses it by virtual address, SPDK registers a PCIe
    # device only memory in hugetlb pages, which the tests do not allocate
    if be_opts["mem"] == "spdk" and "pcie" in device["labels"]:
        if not has_iommu_group(cijoe, device):
            pytest.skip(reason="SPDK without an IOMMU registers hugetlb memory only")
        err, _ = cijoe.run('test "$XNVME_SPDK_IOVA_MODE" = pa')
        if not err:
            pytest.skip(reason="SPDK with iova_mode=pa registers hugetlb memory only")

    # On uio_pci_generic, uPCIe registers only memory in hugetlb pages, also where
    # the device is in an IOMMU group of identity type
    if be_opts["mem"] == "upcie" and "pcie" in device["labels"]:
        uri = device["uri"]
        err, state = cijoe.run(
            f"sh -c 'basename $(readlink -f /sys/bus/pci/devices/{uri}/driver)'"
        )
        if err or "vfio-pci" not in state.output():
            pytest.skip(reason="uPCIe on uio_pci_generic registers hugetlb memory only")


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_mem_map_unmap(cijoe, device, be_opts, cli_args):
    skip_unless_registers_host_memory(cijoe, device, be_opts)

    err, _ = cijoe.run(f"xnvme test map mem_map_unmap {cli_args} --count 31")
    assert not err


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_register_counted(cijoe, device, be_opts, cli_args):
    skip_unless_registers_host_memory(cijoe, device, be_opts)

    err, _ = cijoe.run(f"xnvme test map register_counted {cli_args}")
    assert not err


@xnvme_parametrize(labels=["dev"], opts=["be"])
def test_register_read(cijoe, device, be_opts, cli_args):
    skip_unless_registers_host_memory(cijoe, device, be_opts)

    err, _ = cijoe.run(f"xnvme test map register_read {cli_args}")
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_hip_register_packed(cijoe, device, be_opts, cli_args):
    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="Registers memory from hipMalloc()")

    err, _ = cijoe.run(f"xnvme test map register_packed {cli_args}")
    assert not err


@xnvme_parametrize(labels=["dmabuf"], opts=["be"])
def test_register_packed_async(cijoe, device, be_opts, cli_args):
    """io_uring_dmabuf looks registered device memory up for a command on a queue"""

    err, _ = cijoe.run(f"xnvme test map register_packed_async {cli_args} --direct 1")
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_mem_map_iova_pa(cijoe, device, be_opts, cli_args):
    """SPDK behind an IOMMU in iova_mode=pa refuses memory not in hugetlb pages"""

    if be_opts["mem"] != "spdk":
        pytest.skip(reason="Only SPDK has an iova_mode")
    if not has_iommu_group(cijoe, device):
        pytest.skip(reason="Without an IOMMU, SPDK refuses this in either mode")
    # A served client takes the iova_mode of the server
    if get_homi_id():
        pytest.skip(reason="The server's iova_mode applies, not the client's")

    err, state = cijoe.run(
        f"XNVME_SPDK_IOVA_MODE=pa xnvme test map mem_map_unmap {cli_args} --count 1"
    )
    assert err
    # ENOTSUP on Linux, where SPDK runs
    assert "'xnvme_buf_register()': {errno: -95" in state.output()


def _mptr_registration(cijoe, device, be_opts, cli_args, conclusive=False):
    # uPCIe translates through the registry only where the device consumes
    # physical addresses. Behind an IOMMU the address comes from the mapping
    # instead, so there is nothing for an unregistered buffer to fail to
    # resolve to and the check does not apply. Other backends are asked
    # regardless of how they get there.
    if be_opts["be"].startswith("upcie"):
        uri = device["uri"]
        err, state = cijoe.run(
            f"sh -c 'basename $(readlink -f /sys/bus/pci/devices/{uri}/driver)'"
        )
        if err or "uio_pci_generic" not in state.output():
            pytest.skip(
                reason="uPCIe needs uio_pci_generic; with vfio the IOMMU translates"
            )

    err, state = cijoe.run(f"xnvme test map mptr_registration {cli_args}")
    if conclusive:
        # Every path must accept the registered mbuf, or the check of that path did not run
        assert "INCONCLUSIVE" not in state.output(), state.output()
        assert "SKIPPED:" not in state.output(), state.output()
    elif "INCONCLUSIVE" in state.output():
        pytest.skip(
            reason="namespace has no out-of-band space; mptr is refused regardless"
        )
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_mptr_registration(cijoe, device, be_opts, cli_args):
    """
    Metadata memory the backend has no record of is refused, not submitted.

    The subcommand writes with a registered mbuf first and an unregistered one
    second, reporting itself inconclusive where the namespace has no
    out-of-band space, since such a namespace refuses either write.
    """

    _mptr_registration(cijoe, device, be_opts, cli_args)


@xnvme_parametrize(labels=["meta_sep"], opts=["be"])
def test_mptr_registration_meta_sep(cijoe, device, be_opts, cli_args):
    """test_mptr_registration on a namespace with separate metadata, where it is conclusive"""

    _mptr_registration(cijoe, device, be_opts, cli_args, conclusive=True)


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_hip_register_placement(cijoe, device, be_opts, cli_args):
    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="Registers memory from hipMalloc()")

    # Before Linux 6.15, amdgpu moves every pinned buffer to system memory
    _, state = cijoe.run("uname -r")
    release = re.search(r"(\d+)\.(\d+)", state.output())
    if release and tuple(map(int, release.groups())) < (6, 15):
        pytest.skip(reason="amdgpu keeps a pinned buffer in the GPU from Linux 6.15")

    # Without a server the buffer goes to uPCIe's own registry, and with vfio
    # the server maps it itself: both import it on behalf of uPCIe's misc
    # device, and amdgpu moves it to system memory
    if not get_homi_id():
        pytest.skip(reason="uPCIe's registry imports on behalf of its misc device")
    uri = device["uri"]
    err, state = cijoe.run(
        f"sh -c 'basename $(readlink -f /sys/bus/pci/devices/{uri}/driver)'"
    )
    if err or "uio_pci_generic" not in state.output():
        pytest.skip(reason="With vfio the server imports on behalf of the misc device")

    # uio_pci_generic sets no DMA mask: 32 bits remain unless nvme had the
    # controller, and the server then imports on behalf of the misc device
    _, state = cijoe.run(f"cat /sys/bus/pci/devices/{uri}/dma_mask_bits")
    mask = re.search(r"\d+", state.output())
    if mask and int(mask.group()) <= 32:
        pytest.skip(reason="The controller's DMA mask is 32 bits")

    err, _ = cijoe.run(f"xnvme test map register_placement {cli_args}")
    assert not err
