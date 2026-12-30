import pytest

from ..conftest import cijoe_config_get_device, get_homi_id, xnvme_parametrize


def _skip_without_udmabuf(cijoe, be_opts):
    """upcie registers a udmabuf only with the dmabuf_import module"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Written for upcie, whose I/O goes through the dma-buf")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_rw(cijoe, device, be_opts, cli_args):
    """Writes and reads through a registered udmabuf, also on a queue, identifies into it, and
    reads into it through a second controller"""

    _skip_without_udmabuf(cijoe, be_opts)

    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    alt_uri = f"--alt-uri {second['uri']}" if second else ""
    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf rw {cli_args} {alt_uri}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_inside_upcie(cijoe, device, be_opts, cli_args):
    """On upcie, -EBUSY for what overlaps a registered udmabuf, -EINVAL for a memfd"""

    _skip_without_udmabuf(cijoe, be_opts)

    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    alt_uri = f"--alt-uri {second['uri']}" if second else ""
    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf inside {cli_args} {alt_uri}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_reserved(cijoe, device, be_opts, cli_args):
    """A udmabuf registered at addresses reserved with PROT_NONE"""

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf reserved {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_overlap(cijoe, device, be_opts, cli_args):
    """-EBUSY for host memory and a udmabuf registered over each other"""

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf overlap {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["meta_sep"], opts=["be"])
def test_dmabuf_udmabuf_mptr(cijoe, device, be_opts, cli_args):
    """-EINVAL for a metadata buffer that ends past a registered udmabuf"""

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf mptr {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_shared_page(cijoe, device, be_opts, cli_args):
    """
    Two udmabufs of one memfd that share their first page, each read into at
    its own LBA, receive each its own data; reads only
    """

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf shared-page {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_close_registered(cijoe, device, be_opts, cli_args):
    """
    Closing the controller while a udmabuf is registered through it leaves the
    process no descriptor of the dma-buf but its own; no I/O
    """

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf close-registered {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_many(cijoe, device, be_opts, cli_args):
    """100 udmabufs registered at once, each read into"""

    _skip_without_udmabuf(cijoe, be_opts)

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf many {cli_args}")
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_inside_hip(cijoe, device, be_opts, cli_args):
    """On upcie-hip, -EBUSY for a udmabuf inside one registered through the server

    upcie-hip registers a dma-buf only as a client of a homi server. With a second
    controller, the udmabuf is registered through that one too.
    """

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="Written for upcie-hip")
    if not get_homi_id():
        pytest.skip(reason="upcie-hip registers a dma-buf only through a homi server")
    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    alt_uri = f"--alt-uri {second['uri']}" if second else ""
    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf inside {cli_args} {alt_uri}")
    assert not err, state.output()


@xnvme_parametrize(labels=["dmabuf"], opts=["be"])
def test_dmabuf_udmabuf_inside(cijoe, device, be_opts, cli_args):
    """On io_uring_dmabuf, -EBUSY for what overlaps a registered udmabuf, -EINVAL for a memfd"""

    err, _ = cijoe.run("test -c /dev/udmabuf")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf")

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf inside {cli_args} --direct 1")
    assert not err, state.output()


@xnvme_parametrize(labels=["dmabuf"], opts=["be"])
def test_dmabuf_udmabuf_overlap_io_uring(cijoe, device, be_opts, cli_args):
    """On io_uring_dmabuf, -EBUSY for host memory and a udmabuf registered over each other"""

    err, _ = cijoe.run("test -c /dev/udmabuf")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf")

    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf overlap {cli_args} --direct 1")
    assert not err, state.output()


@xnvme_parametrize(labels=["dmabuf"], opts=["be"])
def test_dmabuf_udmabuf_untranslated(cijoe, device, be_opts, cli_args):
    """On io_uring_dmabuf, -EINVAL for a udmabuf payload the kernel would take untranslated, and a
    read into the udmabuf on a queue"""

    err, _ = cijoe.run("test -c /dev/udmabuf")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf")

    err, state = cijoe.run(
        f"xnvme test dmabuf-udmabuf untranslated {cli_args} --direct 1"
    )
    assert not err, state.output()


def _bar_exporter(cijoe, device, be_opts):
    """
    The device labelled 'bar_exporter': its BAR is memory, which vfio-pci
    exports as a dma-buf. It is not labelled 'pcie', so no HOMI server holds it.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Written for upcie, whose I/O goes through the dma-buf")

    exporter = cijoe_config_get_device(["bar_exporter"])
    if not exporter:
        pytest.skip(reason="Configuration has no device labelled: ['bar_exporter']")
    uri = device["uri"]
    err, state = cijoe.run(
        f"sh -c 'basename $(readlink -f /sys/bus/pci/devices/{uri}/driver)'"
    )
    if err or "vfio-pci" not in state.output():
        pytest.skip(reason="Requires the controller on vfio-pci")

    return exporter


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_vfio_rw(cijoe, device, be_opts, cli_args):
    """
    Writes the namespace from and reads it into a dma-buf of the BAR of the
    device labelled 'bar_exporter', which vfio-pci exports
    """

    exporter = _bar_exporter(cijoe, device, be_opts)

    err, state = cijoe.run(
        f"xnvme test dmabuf-vfio rw {cli_args} --alt-uri {exporter['uri']}"
    )
    assert not err, state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_vfio_close(cijoe, device, be_opts, cli_args):
    """
    Reads into a dma-buf of the exporter's BAR after the second controller it
    was registered through closes
    """

    exporter = _bar_exporter(cijoe, device, be_opts)
    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    if not second:
        pytest.skip(reason="Configuration has no device labelled: ['second_ctrlr']")

    err, state = cijoe.run(
        f"xnvme test dmabuf-vfio close {cli_args}"
        f" --alt-uri {exporter['uri']},{second['uri']}"
    )
    assert not err, state.output()
