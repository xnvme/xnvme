import re

import pytest
import yaml

from ..conftest import (
    XnvmeDriver,
    cijoe_config_inactive_nsid,
    get_homi_id,
    get_osname,
    get_userspace_be,
    xnvme_parametrize,
)


def test_env_library(cijoe):
    err, _ = cijoe.run("xnvme env library")
    assert not err


def test_enum(cijoe):
    """The enumeration is YAML, a mapping also when it finds nothing"""

    XnvmeDriver.kernel_attach(cijoe)
    err, state = cijoe.run("xnvme enum")
    assert not err
    assert "xnvme_cli_enumeration" in yaml.safe_load(state.output())

    XnvmeDriver.kernel_detach(cijoe)
    err, state = cijoe.run("xnvme enum")
    assert not err
    assert "xnvme_cli_enumeration" in yaml.safe_load(state.output())


@xnvme_parametrize(labels=["fabrics"], opts=["be"])
def test_enum_fabrics(cijoe, device, be_opts, cli_args):
    err, _ = cijoe.run(f"xnvme enum --uri {device['uri']}")
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_info_without_a_backend_takes_upcie(cijoe, device, be_opts, cli_args):
    """
    A controller named by its bus address and no backend opens with upcie.

    upcie is tried before SPDK and libvfn, so a build carrying either still
    defaults to it; this says so if the order changes.
    """

    if get_homi_id():
        pytest.skip(reason="A served run has the controller held by the server")
    if be_opts["be"] != "upcie":
        pytest.skip(reason="Checked once, with the controller where upcie wants it")

    err, state = cijoe.run(f"xnvme info {device['uri']}")
    assert not err
    assert "be: 'upcie'" in state.output(), "a bus address opened with another backend"


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_scan(cijoe, device, be_opts, cli_args):
    """
    Verify that xnvme_scan() discovers devices.

    On Linux/FreeBSD: discovers controllers (dtype: 0x1) and tests both
    kernel-attached and kernel-detached states.
    On Windows/macOS: discovers namespaces (dtype: 0x2) only in attached state.
    """
    from ..conftest import cijoe_config_get_all_devices

    osname = get_osname()

    if osname in ["linux", "freebsd", "debian"]:
        bdf = re.compile(r"[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]")
        expected_count = len(
            {
                d["uri"]
                for d in cijoe_config_get_all_devices([])
                if bdf.fullmatch(d["uri"])
            }
        )

        XnvmeDriver.kernel_attach(cijoe)
        err, state = cijoe.run("xnvme scan")
        assert not err

        # Count discovered controllers (dtype: 0x1)
        output = state.output()
        lines = [
            line.strip()
            for line in output.split("\n")
            if line.strip().startswith("- {")
        ]
        scan_count = sum(1 for line in lines if "dtype: 0x1" in line)

        if expected_count > 0:
            assert (
                scan_count == expected_count
            ), f"Expected {expected_count} controllers, found {scan_count}"

        XnvmeDriver.kernel_detach(cijoe)
        err, state = cijoe.run("xnvme scan")
        assert not err

        # Verify controllers are still found when detached
        output = state.output()
        lines = [
            line.strip()
            for line in output.split("\n")
            if line.strip().startswith("- {")
        ]
        scan_count = sum(1 for line in lines if "dtype: 0x1" in line)

        if expected_count > 0:
            assert (
                scan_count == expected_count
            ), f"Expected {expected_count} controllers (detached), found {scan_count}"
    else:
        # Windows/macOS: scan reports namespaces (dtype: 0x2), no detach test
        expected_count = len(cijoe_config_get_all_devices(["pcie"]))

        err, state = cijoe.run("xnvme scan")
        assert not err

        output = state.output()
        lines = [
            line.strip()
            for line in output.split("\n")
            if line.strip().startswith("- {")
        ]
        scan_count = sum(1 for line in lines if "dtype: 0x2" in line)

        if expected_count > 0:
            assert scan_count > 0, "Expected at least one namespace from scan"


def test_scan_iommu_group(cijoe):
    """Each controller xnvme_scan() reports carries the IOMMU group sysfs gives it,
    and each namespace the group of a controller on 'nvme'"""

    if get_osname() != "linux":
        pytest.skip(reason="IOMMU groups are reported on Linux only")

    err, state = cijoe.run("xnvme scan")
    assert not err
    idents = yaml.safe_load(state.output())["xnvme_scan"] or []
    ctrlrs = [ident for ident in idents if ident["dtype"] == 0x1]
    if not ctrlrs:
        pytest.skip(reason="no NVMe controller on the PCI bus")

    for ident in ctrlrs:
        bdf = ident["uri"]
        err, state = cijoe.run(
            f"basename $(readlink /sys/bus/pci/devices/{bdf}/iommu_group) 2>/dev/null"
            " || true"
        )
        assert not err
        group = (
            state.output().strip().splitlines()[-1] if state.output().strip() else ""
        )
        assert (
            str(ident["iommu_group"]) == group
        ), f"{bdf}: {ident['iommu_group']} != {group}"

    groups = {str(c["iommu_group"]) for c in ctrlrs if c["kernel_driver"] == "nvme"}
    for ident in idents:
        if ident["dtype"] == 0x2:
            assert (
                str(ident["iommu_group"]) in groups
            ), f"{ident['uri']}: {ident['iommu_group']} not in {groups}"


def _with_uri_nsid(device, cli_args, nsid):
    """cli_args with the device URI replaced by one naming 'nsid' in its query"""

    return cli_args.replace(device["uri"], f"'{device['uri']}/?nsid={nsid}'", 1)


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_info_uri_nsid(cijoe, device, be_opts, cli_args):
    """A controller URI names its namespace with '/?nsid=<nsid>'"""

    nsid = int(device["nsid"])
    err, state = cijoe.run(f"xnvme info {_with_uri_nsid(device, cli_args, nsid)}")
    assert not err
    assert f"nsid: {nsid:#x}" in state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_info_uri_nsid_inactive(cijoe, device, be_opts, cli_args):
    """A namespace named in the URI that is not active is refused, not replaced"""

    nsid = cijoe_config_inactive_nsid(device)
    err, state = cijoe.run(f"xnvme info {_with_uri_nsid(device, cli_args, nsid)}")
    assert err, f"opened an inactive namespace: {state.output()}"


def test_uri_query_malformed(cijoe):
    """A query naming anything but a namespace is refused"""

    for query in ["?foo=1", "/?nsid=", "/?nsid=0", "/?nsid=1&x=2"]:
        err, _ = cijoe.run(f"xnvme info '1GB{query}' --be ramdisk")
        assert err, f"accepted '1GB{query}'"


@xnvme_parametrize(labels=["dev"], opts=["be", "admin", "sync", "async"])
def test_info(cijoe, device, be_opts, cli_args):
    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err

    output = state.output()

    resolved = {}
    for line in output.split("\n"):
        line = line.strip()
        for key in ["admin", "sync", "async"]:
            if line.startswith(f"{key}: {{id: '"):
                resolved[key] = line.split("'")[1]
        if line.startswith("attr: {name: '"):
            resolved["be"] = line.split("'")[1]

    # Verify each user-specified opt matches the resolved value
    for key in ["be", "admin", "sync", "async"]:
        if key in be_opts:
            assert key in resolved, f"'{key}' not found in xnvme info output"
            assert resolved[key] == be_opts[key], (
                f"Mismatch for '{key}': requested '{be_opts[key]}', "
                f"resolved '{resolved[key]}'"
            )


def _assert_info_csi(cijoe, cli_args, csi, geo_type):
    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err, state.output()

    output = state.output()
    lines = [line.strip() for line in output.split("\n")]
    for expected in [f"csi: {csi}", f"type: {geo_type}"]:
        assert expected in lines, f"missing '{expected}' in:\n{output}"


@xnvme_parametrize(labels=["nvm"], opts=["be", "admin"])
def test_info_csi_nvm(cijoe, device, be_opts, cli_args):
    """An NVM namespace is identified by CSI 0x0 and classified as conventional"""

    _assert_info_csi(cijoe, cli_args, "0x0", "XNVME_GEO_CONVENTIONAL")


@xnvme_parametrize(labels=["zns"], opts=["be", "admin"])
def test_info_csi_zns(cijoe, device, be_opts, cli_args):
    """A zoned namespace is identified by CSI 0x2 and classified as zoned"""

    _assert_info_csi(cijoe, cli_args, "0x2", "XNVME_GEO_ZONED")


@xnvme_parametrize(labels=["file"], opts=["be", "admin"])
def test_info_csi_file(cijoe, device, be_opts, cli_args):
    """A file is identified by CSI 0x1f and classified as conventional"""

    _assert_info_csi(cijoe, cli_args, "0x1f", "XNVME_GEO_CONVENTIONAL")


@xnvme_parametrize(labels=["dev"], opts=["be", "admin"])
def test_cmd_admin(cijoe, device, be_opts, cli_args):
    """Construct and send an admin command (Get Log Page: Error Information)"""

    if be_opts["admin"] == "block":
        pytest.skip(reason="[admin=block] does not support admin-passthru")
    if be_opts["admin"] == "ramdisk":
        pytest.skip(reason="[be=ramdisk] does not implement this admin-opcode")

    # Get Log Page
    opcode = "0x02"
    # Error Information
    lid = "0x1"
    # Controller
    nsid = "0xFFFFFFFF"

    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err

    data_nbytes = 0
    for line in state.output().split("\n"):
        if "lba_nbytes" not in line:
            continue
        key, val = line.split(":")
        data_nbytes = int(val.strip())
        break

    assert data_nbytes > 0

    # Number of dwords to read (NUMDL), zero-based, in the upper half of cdw10
    numdl = data_nbytes // 4 - 1
    cdw10 = f"{(numdl << 16) | int(lid, 16):#x}"

    err, _ = cijoe.run(
        f"xnvme cmd-admin {cli_args} --opcode {opcode} --cdw10 {cdw10} --data-len {data_nbytes} --namespace-id {nsid} --read"
    )
    assert not err


def _lba_nbytes(cijoe, cli_args):
    """The lba_nbytes of the namespace, as 'xnvme info' reports it"""

    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err

    data_nbytes = 0
    for line in state.output().split("\n"):
        if "lba_nbytes" not in line:
            continue
        key, val = line.split(":")
        data_nbytes = int(val.strip())
        break

    assert data_nbytes > 0

    return data_nbytes


@xnvme_parametrize(labels=["dev"], opts=["be", "admin"])
def test_cmd_io(cijoe, device, be_opts, cli_args):
    """Construct and send an I/O command (read)"""

    opcode = "0x02"
    data_nbytes = _lba_nbytes(cijoe, cli_args)

    err, _ = cijoe.run(
        f"xnvme cmd-io {cli_args} --opcode {opcode} --namespace-id {device['nsid']} --data-len {data_nbytes} --read"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be", "admin", "sync"])
def test_cmd_io_write_read(cijoe, device, be_opts, cli_args):
    """Write the first block from stdin, and read it back, with two contents in turn"""

    if be_opts["sync"] == "ramdisk":
        pytest.skip(reason="[be=ramdisk] the device ends with the process writing it")

    data_nbytes = _lba_nbytes(cijoe, cli_args)
    cmd = (
        f"xnvme cmd-io {cli_args} --namespace-id {device['nsid']}"
        f" --data-len {data_nbytes}"
    )

    for char in ("x", "y"):
        err, _ = cijoe.run(
            f"printf '{char * data_nbytes}' | {cmd} --opcode 0x01 --write"
        )
        assert not err

        err, state = cijoe.run(f"{cmd} --opcode 0x02 --read")
        assert not err
        assert state.output().count(f'"{char * 16}"') == data_nbytes // 16


@xnvme_parametrize(labels=["dev"], opts=["be", "admin", "sync"])
def test_cmd_io_read_to_unwritable_file(cijoe, device, be_opts, cli_args):
    """A read whose data cannot be written to --input-file fails with a message"""

    data_nbytes = _lba_nbytes(cijoe, cli_args)

    err, state = cijoe.run(
        f"xnvme cmd-io {cli_args} --opcode 0x02 --namespace-id {device['nsid']}"
        f" --data-len {data_nbytes} --read --input-file /nonexistent/data.out 2>&1"
    )
    assert err, state.output()
    assert "xnvme cmd-io: writing the data failed" in state.output(), state.output()


def _oob_nbytes(cijoe, cli_args):
    """The bytes of metadata per LBA of the namespace, nbytes_oob of 'xnvme info'"""

    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err

    found = re.search(r"^\s*nbytes_oob:\s*(\d+)", state.output(), re.MULTILINE)
    assert found, state.output()

    return int(found.group(1))


@xnvme_parametrize(labels=["meta_sep"], opts=["be", "admin", "sync"])
def test_cmd_io_write_read_metadata(cijoe, device, be_opts, cli_args):
    """Write the first block with metadata from a file, and read the metadata back to a file"""

    data_nbytes = _lba_nbytes(cijoe, cli_args)
    meta_nbytes = _oob_nbytes(cijoe, cli_args)
    assert meta_nbytes > 0, "the namespace has no metadata"

    cmd = (
        f"xnvme cmd-io {cli_args} --namespace-id {device['nsid']}"
        f" --data-len {data_nbytes} --metadata-len {meta_nbytes}"
    )

    # Twice, with other metadata, so that metadata left by an earlier run cannot pass
    for _ in range(2):
        script = "; ".join(
            [
                "set -e",
                "d=$(mktemp -d)",
                f"head -c {meta_nbytes} /dev/urandom > $d/meta.in",
                f"head -c {data_nbytes} /dev/zero"
                f" | {cmd} --opcode 0x01 --write --metadata $d/meta.in",
                f"{cmd} --opcode 0x02 --read --metadata $d/meta.out > /dev/null",
                "cmp $d/meta.in $d/meta.out",
                "rm -r $d",
            ]
        )
        err, state = cijoe.run(f"bash -c '{script}'")
        assert not err, state.output()


@xnvme_parametrize(labels=["dev"], opts=["be", "sync"])
def test_cmd_io_inactive_nsid(cijoe, device, be_opts, cli_args):
    """A read to an inactive namespace fails with Status Code Type 7 and EINVAL"""

    if get_osname() != "linux" or be_opts["sync"] != "nvme":
        pytest.skip(
            reason="Only the ioctl path of sync nvme on linux refuses a command with a kernel errno"
        )

    opcode = "0x02"
    nsid = cijoe_config_inactive_nsid(device)
    data_nbytes = _lba_nbytes(cijoe, cli_args)

    err, state = cijoe.run(
        f"xnvme cmd-io {cli_args} --opcode {opcode} --namespace-id {nsid} --data-len {data_nbytes} --read"
    )
    assert err, f"the kernel accepted nsid {nsid}: {state.output()}"
    assert "sct(0x7), sc(0x16)" in state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_homi_id_and_shm_id_must_agree(cijoe, device, be_opts, cli_args):
    """
    Giving both spellings different values is refused; giving both the same is not.

    They name one identifier, so two values means whoever passed them meant one
    runtime and named two. Letting either win would reach a runtime the caller
    did not ask for, which is worse than saying so. The same value twice says
    one thing twice, and is allowed.

    The refusal happens while the options are being built, before any device is
    opened, so this needs no server.
    """

    uri = device["uri"]
    base = (
        f"xnvme info {uri} --dev-nsid {device['nsid']}"
        f" --be {be_opts['be']} --admin {be_opts['be']} --sync {be_opts['be']}"
    )

    err, state = cijoe.run(f"{base} --homi-id 41 --shm_id 42")
    assert err, "two identifiers were accepted; one of them was silently ignored"
    assert (
        "disagree" in state.output()
    ), f"refused, but not for the reason given: {state.output()!r}"

    # What is asserted is that the pair got past the option check, not that the
    # command succeeded: opening the device can fail for reasons of its own,
    # and reading those as "the pair was refused" is how this test lied once.
    _, state = cijoe.run(f"{base} --homi-id 42 --shm_id 42")
    assert (
        "disagree" not in state.output()
    ), f"the same identifier given twice was refused: {state.output()!r}"


def test_frontend_overview(cijoe):
    """Bare xnvme prints the groups rather than every subcommand"""

    err, state = cijoe.run("xnvme")
    assert not err
    assert "Start here:" in state.output()
    assert "xnvme driver" in state.output()
    assert "idfy-ctrlr" not in state.output()


def test_frontend_short_help(cijoe):
    """-h prints the overview, as --help does"""

    err, state = cijoe.run("xnvme -h")
    assert not err
    assert "Start here:" in state.output()


def test_frontend_help_describes(cijoe):
    """--help says what the program is for, under its usage; its man page takes NAME
    from it"""

    err, state = cijoe.run("xnvme perf-storage --help")
    assert not err
    assert re.search(r"^Usage: .*\n\n(?!Where)\S", state.output(), re.MULTILINE)


def test_frontend_group(cijoe):
    err, state = cijoe.run("xnvme cmd")
    assert not err
    assert "cmd-admin" in state.output()


def test_frontend_no_such_command(cijoe):
    """An unknown command is named as such, and exits 1"""

    err, state = cijoe.run("xnvme nosuch; test $? -eq 1")
    assert not err
    assert "no command 'nosuch'" in state.output()


def test_frontend_tests_listed_and_run(cijoe):
    """The installed test programs are found on the exec path, and run through xnvme"""

    err, state = cijoe.run("xnvme test")
    assert not err
    assert "xnvme test nvm" in state.output()

    err, _ = cijoe.run("xnvme test nvm enum")
    assert not err


def test_frontend_missing_arguments_named(cijoe):
    """A program run without its required arguments names them, and its --help"""

    err, state = cijoe.run("xnvme test buf buf_alloc_free; test $? -ne 0")
    assert not err
    assert "<uri>" in state.output()
    assert "--count" in state.output()
    assert "'xnvme test buf buf_alloc_free --help'" in state.output()

    err, state = cijoe.run("xnvme test buf buf_alloc_free /dev/null; test $? -ne 0")
    assert not err
    assert "<uri>" not in state.output()
    assert "--count" in state.output()


def test_frontend_examples_help(cijoe):
    """Each example program prints its usage for --help, as the group listing says"""

    err, state = cijoe.run("xnvme example")
    assert not err
    assert "xnvme example <name> --help" in state.output()

    err, state = cijoe.run("xnvme --list-cmds=example")
    assert not err
    names = state.output().split()
    assert names, "no example programs on the exec path"
    for name in names:
        err, state = cijoe.run(f"xnvme example {name} --help")
        assert not err, f"'xnvme example {name} --help' failed"
        assert (
            "Usage:" in state.output()
        ), f"'xnvme example {name} --help' gave no usage"


def test_frontend_perf_program(cijoe):
    err, state = cijoe.run("xnvme")
    assert not err
    assert "xnvme perf-storage" in state.output()
    assert "xnvme perf-buf" in state.output()
    assert "xnvme perf-xfer" in state.output()

    err, _ = cijoe.run("xnvme perf-storage --help")
    assert not err


def test_frontend_env(cijoe):
    """'xnvme env' is one YAML document, the facts of the system then the library"""

    err, state = cijoe.run("xnvme env")
    assert not err
    doc = yaml.safe_load(state.output())
    assert {"system", "ver", "xnvme_libconf", "xnvme_platform"} <= set(doc)

    if get_osname() == "linux":
        system = doc["system"]
        assert system["iommu"]["groups"] >= 0
        assert {"available", "builtin", "loaded"} <= set(system["vfio-pci"])
        assert "default_kib" in system["hugepages"]
        if "nvme_driver" in system:
            assert system["nvme_driver"]["poll_queues"] >= 0
            assert ("fix" in system["nvme_driver"]) == (
                system["nvme_driver"]["poll_queues"] == 0
            )


def test_frontend_env_sections_named(cijoe):
    """Each section named is printed, and only those"""

    for args, keys in [("system", {"system"}), ("system library", {"system", "ver"})]:
        err, state = cijoe.run(f"xnvme env {args}")
        assert not err
        doc = yaml.safe_load(state.output()) or {}
        assert keys <= set(doc), f"'xnvme env {args}' printed {sorted(doc)}"
        assert ("ver" in doc) == ("library" in args)


def test_frontend_driver(cijoe):
    """Bare 'xnvme driver' is 'xnvme list' and then 'xnvme env', as one YAML document"""

    err, state = cijoe.run("xnvme driver")
    assert not err
    doc = yaml.safe_load(state.output())
    assert {"system", "ver", "xnvme_platform"} <= set(doc)
    if get_osname() in ["linux", "freebsd"]:
        assert "devices" in doc


def test_frontend_driver_refuses_backend_of_no_controller(cijoe):
    """A backend that reaches no controller function, or none at all, binds nothing"""

    if get_osname() not in ["linux", "freebsd"]:
        pytest.skip(reason="'xnvme driver --be' is not implemented on this platform")

    err, state = cijoe.run("xnvme driver --be nosuch --all")
    assert err


def frontend_ctrlr(cijoe, bdf):
    """The 'xnvme list' entry of the controller function at 'bdf'"""

    err, state = cijoe.run("xnvme list")
    assert not err

    return (yaml.safe_load(state.output())["devices"] or {}).get(bdf)


def frontend_pcie_bdf(cijoe, linux_only=False):
    from ..conftest import cijoe_config_get_all_devices

    if get_osname() not in (["linux"] if linux_only else ["linux", "freebsd"]):
        pytest.skip(reason="'xnvme driver --be' is not implemented on this platform")
    for device in cijoe_config_get_all_devices(["pcie"]):
        if device.get("driver_attachment", "kernel") != "none":
            return device["uri"]
    pytest.skip(reason="no PCIe device in the configuration")


def test_frontend_driver_be(cijoe):
    """A controller moves to the driver of a userspace backend, and back to the kernel's"""

    bdf = frontend_pcie_bdf(cijoe)
    be = get_userspace_be()
    XnvmeDriver.kernel_attach(cijoe)
    assert frontend_ctrlr(cijoe, bdf)["driver"] == "nvme"

    err, state = cijoe.run(f"xnvme driver --be {be} {bdf} --force")
    assert not err
    XnvmeDriver.IS_KERNEL_ATTACHED = None
    ctrlr = frontend_ctrlr(cijoe, bdf)
    assert ctrlr["driver"] in ["vfio-pci", "uio_pci_generic", "nic_uio"]
    assert yaml.safe_load(state.output())["devices"] == {
        bdf: {"driver": ctrlr["driver"], "changed": True}
    }

    err, state = cijoe.run(f"xnvme driver --be {be} {bdf}")
    assert not err
    assert yaml.safe_load(state.output())["devices"] == {
        bdf: {"driver": ctrlr["driver"], "changed": False}
    }

    err, _ = cijoe.run(f"xnvme driver --be posix {bdf}")
    assert not err
    assert frontend_ctrlr(cijoe, bdf)["driver"] == "nvme"
    XnvmeDriver.IS_KERNEL_ATTACHED = True


def test_frontend_driver_be_all(cijoe):
    """--all moves every controller, and reports each of them"""

    frontend_pcie_bdf(cijoe)
    be = get_userspace_be()
    XnvmeDriver.kernel_attach(cijoe)

    err, state = cijoe.run("xnvme list")
    assert not err
    bdfs = set(yaml.safe_load(state.output())["devices"] or {})

    err, state = cijoe.run(f"xnvme driver --be {be} --all --force")
    assert not err
    XnvmeDriver.IS_KERNEL_ATTACHED = None
    assert set(yaml.safe_load(state.output())["devices"]) == bdfs

    err, state = cijoe.run("xnvme driver --be posix --all")
    assert not err
    assert set(yaml.safe_load(state.output())["devices"]) == bdfs
    for bdf in bdfs:
        assert frontend_ctrlr(cijoe, bdf)["driver"] == "nvme"
    XnvmeDriver.IS_KERNEL_ATTACHED = True


def test_frontend_driver_refuses_open_namespace(cijoe):
    """A namespace held open by a process keeps its controller on the kernel driver"""

    bdf = frontend_pcie_bdf(cijoe, linux_only=True)
    XnvmeDriver.kernel_attach(cijoe)

    err, state = cijoe.run(
        f"ls /sys/bus/pci/devices/{bdf}/nvme/*/ | grep -m1 -E '^nvme[0-9]+n[0-9]+$'"
    )
    if err or not state.output().strip():
        pytest.skip(reason="the controller has no namespace block device")
    ns = state.output().strip().splitlines()[-1]

    err, _ = cijoe.run(
        f"sleep 60 < /dev/{ns} > /dev/null 2>&1 & echo $! > /tmp/xnvme-hold.pid"
    )
    assert not err
    try:
        err, state = cijoe.run(f"xnvme driver --be upcie {bdf}")
        assert err
        assert "open by sleep (pid" in state.output()
        assert frontend_ctrlr(cijoe, bdf)["driver"] == "nvme"
    finally:
        cijoe.run("kill $(cat /tmp/xnvme-hold.pid); rm -f /tmp/xnvme-hold.pid")


def test_frontend_driver_refuses_open_multipath_namespace(cijoe):
    """A multipath namespace held open through its head keeps its controller on the
    kernel driver, also on a kernel without the head's multipath links in sysfs"""

    frontend_pcie_bdf(cijoe, linux_only=True)
    XnvmeDriver.kernel_attach(cijoe)

    err, state = cijoe.run(
        "ls -d /sys/bus/pci/devices/*/nvme/nvme*/nvme*c*n* 2>/dev/null | head -1"
    )
    if err or not state.output().strip():
        pytest.skip(reason="no controller in a multipath subsystem")
    path = state.output().strip().splitlines()[-1]
    bdf, name = path.split("/")[5], path.split("/")[-1]
    head = re.sub(r"^(nvme\d+)c\d+", r"\1", name)

    err, _ = cijoe.run(
        f"sleep 60 < /dev/{head} > /dev/null 2>&1 & echo $! > /tmp/xnvme-hold.pid"
    )
    assert not err
    try:
        err, state = cijoe.run(f"xnvme driver --be upcie {bdf}")
        assert err
        assert "open by sleep (pid" in state.output()
        assert frontend_ctrlr(cijoe, bdf)["driver"] == "nvme"
    finally:
        cijoe.run("kill $(cat /tmp/xnvme-hold.pid); rm -f /tmp/xnvme-hold.pid")


def frontend_ns(cijoe, bdf):
    """The first namespace block device of the controller at 'bdf', or None"""

    err, state = cijoe.run(
        f"ls /sys/bus/pci/devices/{bdf}/nvme/*/ | grep -m1 -E '^nvme[0-9]+n[0-9]+$'"
    )
    if err or not state.output().strip():
        return None

    return state.output().strip().splitlines()[-1]


def test_frontend_driver_returns_refused_function(cijoe):
    """A function taken off another userspace driver, and refused by the backend's, goes
    back to the driver it was on"""

    bdf = frontend_pcie_bdf(cijoe, linux_only=True)
    err, state = cijoe.run("ls /sys/kernel/iommu_groups | wc -l")
    if err or int(state.output().strip().splitlines()[-1]) == 0:
        pytest.skip(
            reason="needs vfio-pci as the backend's driver, besides uio_pci_generic"
        )
    XnvmeDriver.kernel_attach(cijoe)
    ns = frontend_ns(cijoe, bdf)
    if not ns:
        pytest.skip(reason="the controller has no namespace block device")

    # The magic of an ext4 superblock refuses the attach without --force
    err, _ = cijoe.run(
        f"printf '\\123\\357' | dd of=/dev/{ns} bs=1 seek=1080 conv=notrunc,fsync"
    )
    assert not err
    err, _ = cijoe.run(
        "modprobe uio_pci_generic && "
        f"echo uio_pci_generic > /sys/bus/pci/devices/{bdf}/driver_override && "
        f"echo {bdf} > /sys/bus/pci/devices/{bdf}/driver/unbind && "
        f"echo {bdf} > /sys/bus/pci/drivers_probe"
    )
    XnvmeDriver.IS_KERNEL_ATTACHED = None
    try:
        assert not err
        assert frontend_ctrlr(cijoe, bdf)["driver"] == "uio_pci_generic"

        err, state = cijoe.run(f"xnvme driver --be upcie {bdf}")
        assert err
        row = yaml.safe_load(state.output())["devices"][bdf]
        assert row["driver"] == "uio_pci_generic"
        assert row["changed"] is False
        assert "back on uio_pci_generic" in row["why"]
        assert frontend_ctrlr(cijoe, bdf)["driver"] == "uio_pci_generic"
    finally:
        err, _ = cijoe.run(f"xnvme driver --be posix {bdf}")
        assert not err
        XnvmeDriver.IS_KERNEL_ATTACHED = True
        ns = frontend_ns(cijoe, bdf)
        cijoe.run(
            f"dd if=/dev/zero of=/dev/{ns} bs=1 seek=1080 count=2 conv=notrunc,fsync"
        )


def test_frontend_driver_nic_uio_reload_spares_one_in_use(cijoe):
    """Attaching a controller reloads nic_uio, which would detach the controllers already
    on it; one of them in use refuses the attach and both stay where they are"""

    from ..conftest import cijoe_config_get_all_devices

    if get_osname() != "freebsd":
        pytest.skip(reason="nic_uio is FreeBSD's")
    bdfs = [d["uri"] for d in cijoe_config_get_all_devices(["pcie"])]
    if len(bdfs) < 2:
        pytest.skip(reason="needs two controllers")
    held, other = bdfs[0], bdfs[1]
    XnvmeDriver.kernel_attach(cijoe)

    err, _ = cijoe.run(f"xnvme driver --be spdk {held} --force")
    assert not err
    XnvmeDriver.IS_KERNEL_ATTACHED = None
    bus, dev, func = (int(x, 16) for x in re.split(r"[:.]", held)[1:])
    err, _ = cijoe.run(
        f"sleep 60 < /dev/uio@pci:{bus}:{dev}:{func} > /dev/null 2>&1 &"
        " echo $! > /tmp/xnvme-hold.pid"
    )
    assert not err
    try:
        for targets in (other, f"{held} {other}"):
            err, state = cijoe.run(f"xnvme driver --be spdk {targets} --force")
            assert err
            assert f"detaches {held}" in state.output()
            assert frontend_ctrlr(cijoe, held)["driver"] == "nic_uio"
            assert frontend_ctrlr(cijoe, other)["driver"] == "nvme"
    finally:
        cijoe.run("kill $(cat /tmp/xnvme-hold.pid); rm -f /tmp/xnvme-hold.pid")
        XnvmeDriver.kernel_attach(cijoe)


IDFY_CTRLR = "--opcode=0x06 --cdw10=1 --data-len=4096 --read --raw-binary"


def test_frontend_cmd_admin_matches_nvme_cli(cijoe):
    """The same command line gives the same answer from nvme-cli and from xnvme, on the
    kernel path and, after an attach, on the userspace one"""

    bdf = frontend_pcie_bdf(cijoe)
    XnvmeDriver.kernel_attach(cijoe)
    err, _ = cijoe.run("command -v nvme")
    if err:
        pytest.skip(reason="nvme-cli is not installed")

    err, state = cijoe.run(f"ls /sys/bus/pci/devices/{bdf}/nvme/")
    assert not err
    ctrl = state.output().split()[-1]
    err, state = cijoe.run(
        f"ls /sys/bus/pci/devices/{bdf}/nvme/{ctrl}/ | grep -m1 -E '^nvme[0-9]+n[0-9]+$'"
    )
    if err:
        pytest.skip(reason="the controller has no namespace block device")
    ns = state.output().split()[-1]

    err, state = cijoe.run(
        f"nvme admin-passthru /dev/{ctrl} {IDFY_CTRLR} 2>/dev/null | sha256sum"
    )
    assert not err
    expected = state.output().split()[0]
    err, state = cijoe.run(
        f"xnvme cmd-admin /dev/{ns} {IDFY_CTRLR} 2>/dev/null | sha256sum"
    )
    assert not err
    assert state.output().split()[0] == expected

    err, _ = cijoe.run(f"xnvme driver --be upcie {bdf} --force")
    assert not err
    XnvmeDriver.IS_KERNEL_ATTACHED = None
    try:
        err, state = cijoe.run(
            f"xnvme cmd-admin {bdf} {IDFY_CTRLR} --be upcie 2>/dev/null | sha256sum"
        )
        assert not err
        assert state.output().split()[0] == expected
    finally:
        err, _ = cijoe.run(f"xnvme driver --be posix {bdf}")
    assert not err
    XnvmeDriver.IS_KERNEL_ATTACHED = True
