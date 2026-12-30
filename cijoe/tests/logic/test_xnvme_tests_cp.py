import json
import re
import struct

import pytest

from ..conftest import cijoe_config_get_device, xnvme_cli_args, xnvme_parametrize

# Program Type C1h, a vendor-specific downloadable program type (Computational Programs 1.3,
# Figure 29), is OpenCL C source on vfu_csd. Without program data, vfu_csd runs the only kernel
# of the program with one work-item per dword of Memory Range 1, passing the ranges and then
# CPARAM1 and CPARAM2.
PTYPE_OPENCL_C = 0xC1
ADDC = b"""__kernel void addc(__global uint *y, ulong cparam1, ulong cparam2)
{
\ty[get_global_id(0)] += (uint)cparam1;
}
"""
PIND = 1
NDWORDS = 1024


def entries_of(output, member):
    """The entries of a log page that the YAML 'output' of its printer gives as the member
    'member', a flow sequence of JSON objects on one line"""

    prefix = f"  {member}: "
    for line in output.splitlines():
        if line.startswith(prefix):
            return json.loads(line[len(prefix) :])
    raise AssertionError(f"no '{member}' in:\n{output}")


def slm_of(be_opts):
    """The memory namespace in the configuration that the backend options of the test reach,
    and the CLI arguments that open it; the generic device of each namespace has a name of
    its own, so the memory namespace is a device entry of its own, labelled "slm" """

    device = cijoe_config_get_device(["slm"] + be_opts["label"])
    if not device:
        pytest.skip(reason=f"no memory namespace labelled {['slm'] + be_opts['label']}")
    opts = {k: v for k, v in be_opts.items() if k in ["be", "admin"]}

    return device, xnvme_cli_args(device, opts)


def run_program(cijoe, be_opts, cli_args, tmp_path, exec_args):
    """Write a pattern to the memory namespace, load and activate 'addc', run it with
    'exec_args' and CPARAM1 7, and return the pattern and the dwords read back"""

    _, slm = slm_of(be_opts)
    pattern = [(i * 2654435761) & 0xFFFFFFF0 for i in range(NDWORDS)]

    local = tmp_path / "pattern.bin"
    local.write_bytes(struct.pack(f"<{NDWORDS}I", *pattern))
    kernel = tmp_path / "addc.cl"
    kernel.write_bytes(ADDC)
    assert cijoe.put(str(local), "/tmp/cp-pattern.bin")
    assert cijoe.put(str(kernel), "/tmp/cp-addc.cl")

    err, _ = cijoe.run(
        f"xnvme test slm write {slm} --offset 0 --data-input /tmp/cp-pattern.bin"
    )
    assert not err

    cijoe.run(f"xnvme test cp deactivate {cli_args} --pind {PIND}")
    cijoe.run(f"xnvme test cp unload {cli_args} --pind {PIND}")
    err, _ = cijoe.run(
        f"xnvme test cp load {cli_args} --pind {PIND} --ptype {PTYPE_OPENCL_C:#x}"
        " --data-input /tmp/cp-addc.cl"
    )
    assert not err
    err, _ = cijoe.run(f"xnvme test cp activate {cli_args} --pind {PIND}")
    assert not err

    err, state = cijoe.run(
        f"xnvme test cp exec {cli_args} --pind {PIND} --cparam1 0x7 {exec_args}"
    )
    assert not err, state.output()

    err, state = cijoe.run(
        f"xnvme test slm read {slm} --offset 0 --data-nbytes {NDWORDS * 4}"
        " --data-output /tmp/cp-result.bin"
    )
    assert not err
    result = tmp_path / "result.bin"
    assert cijoe.get("/tmp/cp-result.bin", str(result))

    cijoe.run(f"xnvme test cp deactivate {cli_args} --pind {PIND}")
    cijoe.run(f"xnvme test cp unload {cli_args} --pind {PIND}")

    return pattern, list(struct.unpack(f"<{NDWORDS}I", result.read_bytes()))


def test_enum(cijoe):
    err, _ = cijoe.run("xnvme test cp enum")
    assert not err


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_info_csi_cp(cijoe, device, be_opts, cli_args):
    """A compute namespace is identified by CSI 0x4 and classified as XNVME_GEO_CP"""

    err, state = cijoe.run(f"xnvme info {cli_args}")
    assert not err, state.output()

    lines = [line.strip() for line in state.output().split("\n")]
    for expected in ["csi: 0x4", "type: XNVME_GEO_CP"]:
        assert expected in lines, f"missing '{expected}' in:\n{state.output()}"


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_idfy_and_logs(cijoe, device, be_opts, cli_args):
    for sub in ["idfy-ns", "idfy-ctrlr", "log-programs", "log-ptypes", "log-rsets"]:
        err, _ = cijoe.run(f"xnvme test cp {sub} {cli_args}")
        assert not err, sub


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_exec_without_program_fails(cijoe, device, be_opts, cli_args):
    """Execute Program of an index without an activated program completes with an error"""

    cijoe.run(f"xnvme test cp deactivate {cli_args} --pind 65535")
    err, _ = cijoe.run(f"xnvme test cp exec {cli_args} --pind 1")
    assert err


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_exec_on_memory_range_set(cijoe, device, be_opts, cli_args, tmp_path):
    """A program run on a Memory Range Set changes the bytes of the memory namespace"""

    nsid = slm_of(be_opts)[0]["nsid"]
    err, state = cijoe.run(
        f"xnvme test cp rset-create {cli_args} --ranges {nsid}:0:{NDWORDS * 4}"
    )
    assert not err, state.output()
    found = re.search(r"rset: \{rsid: (\d+),", state.output())
    assert found, state.output()
    rsid = int(found.group(1))

    try:
        err, state = cijoe.run(f"xnvme test cp log-rsets {cli_args}")
        assert not err
        rsets = entries_of(state.output(), "memory_range_set")
        assert rsid in [rset["rsid"] for rset in rsets], state.output()

        pattern, result = run_program(
            cijoe, be_opts, cli_args, tmp_path, f"--rsid {rsid}"
        )
    finally:
        cijoe.run(f"xnvme test cp rset-delete {cli_args} --rsid {rsid}")

    assert result == [(value + 7) & 0xFFFFFFFF for value in pattern]


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_exec_on_ranges_in_the_command(cijoe, device, be_opts, cli_args, tmp_path):
    """A program run on Memory Range Descriptors in the data buffer, RSID 0h and NUMR 1"""

    # Execute Program carries DLEN in CDW4, Computational Programs 1.3, Figure 18; the Linux NVMe
    # passthrough takes CDW4-5 as the user address of a metadata buffer, so DLEN does not reach
    # the controller through its devices
    if {"bdev", "cdev"} & set(be_opts["label"]):
        pytest.skip(
            reason="the Linux NVMe passthrough does not pass CDW4 to the controller"
        )

    nsid = slm_of(be_opts)[0]["nsid"]
    pattern, result = run_program(
        cijoe, be_opts, cli_args, tmp_path, f"--ranges {nsid}:0:{NDWORDS * 4}"
    )

    assert result == [(value + 7) & 0xFFFFFFFF for value in pattern]


@xnvme_parametrize(labels=["cp"], opts=["be", "admin"])
def test_program_list_shows_the_loaded_program(
    cijoe, device, be_opts, cli_args, tmp_path
):
    """After Load Program and activation, the Program List has the program as activated"""

    kernel = tmp_path / "addc.cl"
    kernel.write_bytes(ADDC)
    assert cijoe.put(str(kernel), "/tmp/cp-addc.cl")

    cijoe.run(f"xnvme test cp deactivate {cli_args} --pind {PIND}")
    cijoe.run(f"xnvme test cp unload {cli_args} --pind {PIND}")
    err, _ = cijoe.run(
        f"xnvme test cp load {cli_args} --pind {PIND} --ptype {PTYPE_OPENCL_C:#x}"
        " --data-input /tmp/cp-addc.cl"
    )
    assert not err
    err, _ = cijoe.run(f"xnvme test cp activate {cli_args} --pind {PIND}")
    assert not err

    try:
        err, state = cijoe.run(f"xnvme test cp log-programs {cli_args}")
        assert not err
        # The Program Index of a descriptor is its index in the list. PEOCC 01b and ACT 1b are
        # bits 1:0 and 2 of byte 0, Computational Programs 1.3, Figure 27
        program = entries_of(state.output(), "program")[PIND]
        assert program["byte_00"] == {"val": 5, "peocc": 1, "act": 1, "pit": 0}, program
        assert program["ptype"] == PTYPE_OPENCL_C, program
    finally:
        cijoe.run(f"xnvme test cp deactivate {cli_args} --pind {PIND}")
        cijoe.run(f"xnvme test cp unload {cli_args} --pind {PIND}")
