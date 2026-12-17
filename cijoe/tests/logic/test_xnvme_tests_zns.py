import os
import re

import pytest

from ..conftest import get_osname, xnvme_cli_args, xnvme_parametrize


def test_enum(cijoe):
    err, _ = cijoe.run("xnvme test zns enum")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin"])
def test_info(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test zns info {cli_args}")
    assert not err


@xnvme_parametrize(labels=["zns", "changes_log"], opts=["be", "admin"])
def test_changes(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test zns changes {cli_args}")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin"])
def test_idfy_ctrlr(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test zns idfy-ctrlr {cli_args}")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin"])
def test_idfy_ns(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme test zns idfy-ns {cli_args}")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin"])
def test_idfy_ns_zone_limits(cijoe, device, be_opts, cli_args):
    if be_opts["admin"] != "block":
        pytest.skip(reason="only [admin=block] reads the zone limits from sysfs")

    err, idfy = cijoe.run(f"xnvme test zns idfy-ns {cli_args}")
    assert not err, idfy.output()

    queue = f"/sys/block/{os.path.basename(device['uri'])}/queue"
    for field, attr in [("mor", "max_open_zones"), ("mar", "max_active_zones")]:
        err, sysfs = cijoe.run(f"cat {queue}/{attr}")
        assert not err, sysfs.output()

        nzones = int(sysfs.output().strip())
        reported = int(re.search(rf"^\s*{field}: (\d+)$", idfy.output(), re.M).group(1))
        assert reported == (nzones - 1 if nzones else 0xFFFFFFFF), idfy.output()


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_append(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] in ["psync", "block"]:
        pytest.skip(reason="ENOSYS: sync=[psync,block] cannot do mgmt send/receive")

    admin_opts = {k: be_opts[k] for k in ["be", "admin"]}
    admin_args = xnvme_cli_args(device, admin_opts)

    nlb = "1"
    slba = "0x0"

    err, _ = cijoe.run(f"xnvme test zns mgmt-reset {admin_args} --slba {slba}")
    assert not err

    for _ in range(3):
        err, _ = cijoe.run(
            f"xnvme test zns append {cli_args} --slba {slba} --nlb {nlb}"
        )
        assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_report_all(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] == "psync":
        pytest.skip(reason="ENOSYS: psync(pwrite/pread) cannot do mgmt send/receive")

    err, _ = cijoe.run(f"xnvme test zns report {cli_args}")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_report_limit(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] == "psync":
        pytest.skip(reason="ENOSYS: psync(pwrite/pread) cannot do mgmt send/receive")

    err, _ = cijoe.run(f"xnvme test zns report {cli_args} --slba 0x0 --limit 1")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_report_single(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] == "psync":
        pytest.skip(reason="ENOSYS: psync(pwrite/pread) cannot do mgmt send/receive")

    err, _ = cijoe.run(f"xnvme test zns report {cli_args} --slba 0x26400 --limit 1")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_report_some(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] == "psync":
        pytest.skip(reason="ENOSYS: psync(pwrite/pread) cannot do mgmt send/receive")

    err, _ = cijoe.run(f"xnvme test zns report {cli_args} --slba 0x1dc00 --limit 10")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_read(cijoe, device, be_opts, cli_args):
    if be_opts["sync"] in ["psync", "block"]:
        pytest.skip(reason="ENOSYS: sync=[psync,block] cannot do mgmt send/receive")

    err, _ = cijoe.run(f"xnvme test zns read {cli_args} --slba 0x0 --nlb 0")
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_reset_report_write_report(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] in ["psync", "block"]:
        pytest.skip(reason="ENOSYS: sync=[psync,block] cannot do mgmt send/receive")

    slba = "0x0"
    nlb = "0"
    limit = "0"

    err, _ = cijoe.run(f"xnvme test zns mgmt-reset {cli_args} --slba {slba}")
    assert not err

    err, _ = cijoe.run(
        f"xnvme test zns report {cli_args} --slba {slba} --limit {limit}"
    )
    assert not err

    err, _ = cijoe.run(f"xnvme test zns write {cli_args} --slba {slba} --nlb {nlb}")
    assert not err

    err, _ = cijoe.run(
        f"xnvme test zns report {cli_args} --slba {slba} --limit {limit}"
    )
    assert not err


@xnvme_parametrize(labels=["zns"], opts=["be", "admin", "sync"])
def test_reset_open_report(cijoe, device, be_opts, cli_args):
    if get_osname() == "freebsd" and be_opts["be"] not in [
        "spdk",
        "ramdisk_emu",
        "ramdisk_thrpool",
    ]:
        pytest.skip(reason="Freebsd kernel doesn't support zns")
    if be_opts["sync"] in ["psync", "block"]:
        pytest.skip(reason="ENOSYS: sync=[psync,block] cannot do mgmt send/receive")

    slba = "0x0"
    limit = "1"

    err, _ = cijoe.run(f"xnvme test zns mgmt-reset {cli_args} --slba {slba}")
    assert not err

    err, _ = cijoe.run(f"xnvme test zns mgmt-open {cli_args} --slba {slba}")
    assert not err

    err, _ = cijoe.run(
        f"xnvme test zns report {cli_args} --slba {slba} --limit {limit}"
    )
    assert not err
