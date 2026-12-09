import pytest

from ..conftest import cijoe_config_get_device, xnvme_parametrize


def _skip_without_udmabuf(cijoe, be_opts):
    """upcie registers a udmabuf only with the dmabuf_import module"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Written for upcie, whose I/O goes through the dma-buf")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_udmabuf_rw(cijoe, device, be_opts, cli_args):
    """Writes and reads through a registered udmabuf, and through a second controller"""

    _skip_without_udmabuf(cijoe, be_opts)

    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    alt_uri = f"--alt-uri {second['uri']}" if second else ""
    err, state = cijoe.run(f"xnvme test dmabuf-udmabuf rw {cli_args} {alt_uri}")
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
    """On io_uring_dmabuf, -EINVAL for a udmabuf payload the kernel would take untranslated"""

    err, _ = cijoe.run("test -c /dev/udmabuf")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf")

    err, state = cijoe.run(
        f"xnvme test dmabuf-udmabuf untranslated {cli_args} --direct 1"
    )
    assert not err, state.output()


def _bar_exporter(cijoe, be_opts):
    """
    The device labelled 'bar_exporter': its BAR is memory, which vfio-pci
    exports as a dma-buf. It is not labelled 'pcie', so no HOMI server holds it.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="Written for upcie, whose I/O goes through the dma-buf")

    exporter = cijoe_config_get_device(["bar_exporter"])
    if not exporter:
        pytest.skip(reason="Configuration has no device labelled: ['bar_exporter']")

    return exporter


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_dmabuf_vfio_rw(cijoe, device, be_opts, cli_args):
    """
    Writes the namespace from and reads it into a dma-buf of the BAR of the
    device labelled 'bar_exporter', which vfio-pci exports
    """

    exporter = _bar_exporter(cijoe, be_opts)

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

    exporter = _bar_exporter(cijoe, be_opts)
    second = cijoe_config_get_device(be_opts["label"] + ["second_ctrlr"])
    if not second:
        pytest.skip(reason="Configuration has no device labelled: ['second_ctrlr']")

    err, state = cijoe.run(
        f"xnvme test dmabuf-vfio close {cli_args}"
        f" --alt-uri {exporter['uri']},{second['uri']}"
    )
    assert not err, state.output()
