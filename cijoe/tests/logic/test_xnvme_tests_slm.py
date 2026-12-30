import pytest

from ..conftest import xnvme_parametrize

NBYTES = 4096


def test_enum(cijoe):
    err, _ = cijoe.run("xnvme test slm enum")
    assert not err


@xnvme_parametrize(labels=["slm"], opts=["be", "admin"])
def test_info_csi_slm(cijoe, device, be_opts, cli_args):
    """A memory namespace is identified by CSI 0x3 and classified as XNVME_GEO_SLM"""

    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err, state.output()

    lines = [line.strip() for line in state.output().split("\n")]
    for expected in ["csi: 0x3", "type: XNVME_GEO_SLM"]:
        assert expected in lines, f"missing '{expected}' in:\n{state.output()}"


@xnvme_parametrize(labels=["slm"], opts=["be", "admin"])
def test_idfy(cijoe, device, be_opts, cli_args):
    for sub in ["idfy-ns", "idfy-ctrlr", "log-addressable"]:
        err, _ = cijoe.run(f"xnvme test slm {sub} {cli_args}")
        assert not err, sub


@xnvme_parametrize(labels=["slm"], opts=["be", "admin"])
def test_write_read(cijoe, device, be_opts, cli_args):
    """The bytes that Memory Write stores at an offset are the bytes Memory Read returns"""

    offset = 2 * NBYTES
    err, _ = cijoe.run(f"head -c {NBYTES} /dev/urandom > /tmp/slm-wr.in")
    assert not err

    err, _ = cijoe.run(
        f"xnvme test slm write {cli_args} --offset {offset} --data-input /tmp/slm-wr.in"
    )
    assert not err
    err, _ = cijoe.run(
        f"xnvme test slm read {cli_args} --offset {offset} --data-nbytes {NBYTES}"
        " --data-output /tmp/slm-wr.out"
    )
    assert not err

    err, _ = cijoe.run("cmp /tmp/slm-wr.in /tmp/slm-wr.out")
    assert not err


@xnvme_parametrize(labels=["slm"], opts=["be", "admin"])
def test_fill(cijoe, device, be_opts, cli_args):
    """Memory Fill zeroes its range, Subsystem Local Memory 1.3, 3.2.2"""

    err, _ = cijoe.run(f"head -c {NBYTES} /dev/urandom > /tmp/slm-fill.in")
    assert not err
    err, _ = cijoe.run(
        f"xnvme test slm write {cli_args} --offset 0 --data-input /tmp/slm-fill.in"
    )
    assert not err

    err, _ = cijoe.run(
        f"xnvme test slm fill {cli_args} --offset 0 --data-nbytes {NBYTES}"
    )
    assert not err
    err, _ = cijoe.run(
        f"xnvme test slm read {cli_args} --offset 0 --data-nbytes {NBYTES}"
        " --data-output /tmp/slm-fill.out"
    )
    assert not err

    err, _ = cijoe.run(f"head -c {NBYTES} /dev/zero | cmp - /tmp/slm-fill.out")
    assert not err


@xnvme_parametrize(labels=["slm"], opts=["be", "admin"])
def test_copy(cijoe, device, be_opts, cli_args):
    """Memory Copy in Copy Descriptor Format 4h copies two ranges to one destination"""

    # The Linux NVMe driver returns EACCES to a Set Features of Host Behavior Support from
    # userspace, so the host cannot enable Copy Descriptor Format 4h through its devices
    if {"bdev", "cdev"} & set(be_opts["label"]):
        pytest.skip(
            reason="the Linux NVMe driver returns EACCES to Set Features 16h from userspace"
        )

    nsid = device["nsid"]
    err, _ = cijoe.run(f"head -c {2 * NBYTES} /dev/urandom > /tmp/slm-copy.in")
    assert not err
    err, _ = cijoe.run(
        f"xnvme test slm write {cli_args} --offset 0 --data-input /tmp/slm-copy.in"
    )
    assert not err

    # The second half first, so the copy is not one range read back as it was written
    ranges = f"{nsid}:{NBYTES}:{NBYTES},{nsid}:0:{NBYTES}"
    err, _ = cijoe.run(
        f"xnvme test slm copy {cli_args} --offset {4 * NBYTES} --ranges {ranges}"
    )
    assert not err
    err, _ = cijoe.run(
        f"xnvme test slm read {cli_args} --offset {4 * NBYTES} --data-nbytes {2 * NBYTES}"
        " --data-output /tmp/slm-copy.out"
    )
    assert not err

    err, _ = cijoe.run(
        f"(tail -c {NBYTES} /tmp/slm-copy.in; head -c {NBYTES} /tmp/slm-copy.in)"
        " | cmp - /tmp/slm-copy.out"
    )
    assert not err


@xnvme_parametrize(labels=["slm"], opts=["be"])
def test_unaligned_is_refused(cijoe, device, be_opts, cli_args):
    """Memory Read and Memory Fill take only dword granular offsets and lengths"""

    for args in ["read --offset 2 --data-nbytes 4", "fill --offset 0 --data-nbytes 6"]:
        err, _ = cijoe.run(f"xnvme test slm {args} {cli_args}")
        assert err, args
