import base64

import pytest
import yaml

from ..conftest import (
    cijoe_config_inactive_nsid,
    get_homi_id,
    get_osname,
    skip_if_gpu_doorbells_unsupported,
    xnvme_parametrize,
)


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_read(cijoe, device, be_opts, cli_args):
    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage run --iopattern read --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_write(cijoe, device, be_opts, cli_args):
    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage run --iopattern write --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_randread(cijoe, device, be_opts, cli_args):
    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_randwrite(cijoe, device, be_opts, cli_args):
    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage run --iopattern randwrite --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_reports_numa_locality(cijoe, device, be_opts, cli_args):
    """A run prints, per job, the NUMA nodes of its CPU, its device and its payload"""

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern randread --qdepth 8 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err

    lines = state.output().splitlines()
    heads = [i for i, line in enumerate(lines) if line.strip() == "NUMA locality"]
    assert heads, state.output()

    # The header, then one row per job: CPU, CPU node, device, device node, payload node, pages
    row = lines[heads[-1] + 2].split()
    assert row[0] == "0", state.output()
    assert row[2] == device["uri"], state.output()
    if get_osname() == "linux":
        assert row[1].isdigit(), state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_randread_reap(cijoe, device, be_opts, cli_args):
    """Completions retrieved with xnvme_queue_reap() instead of called back"""

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --completion reap --be {be_opts['be']} {homi_arg}"
        f" {device['uri']}"
    )
    assert not err

    # The exit status is zero also when no reap returned an I/O, so read the result
    total = [line.split() for line in state.output().splitlines() if "Total:" in line]
    assert total, state.output()
    assert float(total[-1][1]) > 0 and int(total[-1][3]) == 0, state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_completion_unknown(cijoe, device, be_opts, cli_args):
    """--completion takes 'cb' or 'reap', and the run fails for anything else"""

    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --completion nosuch --be {be_opts['be']} {device['uri']}"
    )
    assert err, "an unknown --completion was accepted"
    assert "unknown completion 'nosuch'" in state.output(), state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_verify(cijoe, device, be_opts, cli_args):
    if be_opts["be"] == "ramdisk":
        pytest.skip(
            reason="The ramdisk's async interface, nil, completes IO moving no data"
        )

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage verify --iosize 4096 --count 64"
        f" --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_verify_reap(cijoe, device, be_opts, cli_args):
    """Data written and read back with completions reaped"""

    if be_opts["be"] == "ramdisk":
        pytest.skip(
            reason="The ramdisk's async interface, nil, completes IO moving no data"
        )

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, _ = cijoe.run(
        f"xnvme perf-storage verify --iosize 4096 --count 64 --completion reap"
        f" --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err


METADATA_BUFFER_BACKENDS = ("upcie", "upcie-cuda", "upcie-hip", "spdk", "libvfn")


@xnvme_parametrize(labels=["pi1"], opts=["be"])
def test_verify_separate_metadata(cijoe, device, be_opts, cli_args):
    """No backend fails verify on a namespace with separate metadata: one taking a
    metadata buffer verifies it too, one that does not, or hides the metadata, the
    data alone"""

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage verify --iosize 4096 --count 16"
        f" --be {be_opts['be']} {homi_arg} '{device['uri']}/?nsid={device['nsid']}'"
    )
    assert not err, state.output()
    if be_opts["be"] in METADATA_BUFFER_BACKENDS:
        assert "in a buffer of its own" in state.output(), state.output()


GPU_BACKENDS = ("upcie-cuda", "upcie-hip")


def _verify_gpu(cijoe, device, be_opts, iosize, extra=""):
    """Write and read back from buffers in GPU memory; returns what 'verify' printed"""

    if be_opts["be"] not in GPU_BACKENDS:
        pytest.skip(reason="Only the GPU backends put data buffers in device memory")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage verify --iosize {iosize} --count 16 {extra}"
        f" --be {be_opts['be']} {homi_arg} '{device['uri']}/?nsid={device['nsid']}'"
    )
    assert not err, state.output()

    return state.output()


@pytest.mark.parametrize("iosize", [4096, 8192, 16384, 131072])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_verify_gpu_payload(cijoe, device, be_opts, cli_args, iosize):
    """
    Each way a command points at its data, with the data in GPU memory

    With 4 KiB pages: PRP1 alone, PRP1 and PRP2, and PRP1 with a PRP list of three and
    of 31 entries.
    """

    _verify_gpu(cijoe, device, be_opts, iosize)


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_verify_gpu_p2p_cq_mirror(cijoe, device, be_opts, cli_args):
    """Completions land in GPU memory and a GPU kernel mirrors them to the host"""

    _verify_gpu(cijoe, device, be_opts, 16384, "--p2p-cq-mirror")


@pytest.mark.parametrize("nqueues", [2, 3])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_p2p_cq_mirror_nqueues(cijoe, device, be_opts, cli_args, nqueues):
    """run completes every command on 'nqueues' queues of the device, each on a CPU of
    its own, whose completions land in GPU memory and a GPU kernel mirrors"""

    if be_opts["be"] not in GPU_BACKENDS:
        pytest.skip(reason="Only the GPU backends complete into GPU memory")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    # A queue whose completions do not reach the kernel waits without end
    err, state = cijoe.run(
        f"timeout 120 xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096"
        f" --runtime 2 --cpumask {hex((1 << nqueues) - 1)} --nqueues {nqueues}"
        f" --p2p-cq-mirror --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert not err, state.output()

    rows = [
        line.split()
        for line in state.output().splitlines()
        if line.strip().startswith(device["uri"])
    ]
    assert rows, state.output()
    assert rows[0][-1] == "0", state.output()
    assert float(rows[0][-3]) > 0, state.output()


@xnvme_parametrize(labels=["meta_sep"], opts=["be"])
def test_verify_gpu_metadata(cijoe, device, be_opts, cli_args):
    """Metadata in a buffer of its own in GPU memory, through the metadata pointer"""

    output = _verify_gpu(cijoe, device, be_opts, 16384)
    assert "in a buffer of its own" in output, "the namespace has no separate metadata"


@xnvme_parametrize(labels=["pcie"], opts=["be"])
@pytest.mark.parametrize("qdepth", [32, 64])
def test_cuda_run_randread(cijoe, device, be_opts, cli_args, qdepth):
    """A CUDA kernel keeps reads in flight on GPU-resident queues, and none fails;
    at --qdepth 64 the kernel submits and reaps in two groups of 32"""

    if be_opts["be"] != "upcie-cuda":
        pytest.skip(reason="cuda-run drives GPU-resident queues of upcie-cuda")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage cuda-run --iopattern randread --qdepth {qdepth} --iosize 4096"
        f" --runtime 3 {homi_arg} {device['uri']}"
    )
    assert not err, state.output()

    total = [line.split() for line in state.output().splitlines() if "Total:" in line]
    assert total, state.output()
    assert float(total[-1][1]) > 0 and int(total[-1][3]) == 0, state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_cuda_verify(cijoe, device, be_opts, cli_args):
    """A CUDA kernel writes an LBA-stamped pattern and reads back the same data"""

    if be_opts["be"] != "upcie-cuda":
        pytest.skip(reason="cuda-verify drives GPU-resident queues of upcie-cuda")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage cuda-verify --iosize 4096 --qdepth 32 --nqueues 2"
        f" {homi_arg} {device['uri']}"
    )
    assert not err, state.output()
    assert " 0 mismatches" in state.output(), state.output()


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_run_qdepth_past_the_pool_is_refused(cijoe, device, be_opts, cli_args):
    """A queue deeper than the 1024 commands uPCIe tracks per queue is refused"""

    if not be_opts["be"].startswith("upcie"):
        pytest.skip(reason="The per-queue command limit is uPCIe's")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern read --qdepth 2048 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg} {device['uri']}"
    )
    assert err, "a queue deeper than the backend tracks was accepted"
    assert "is more than one queue" in state.output(), "the run failed on another error"


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_run_uri_nsid(cijoe, device, be_opts, cli_args):
    """A device URI names its namespace with '/?nsid=<nsid>'"""

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, _ = cijoe.run(
        f"xnvme perf-storage run --iopattern read --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg}"
        f" '{device['uri']}/?nsid={device['nsid']}'"
    )
    assert not err


@xnvme_parametrize(labels=["pcie", "nvm"], opts=["be"])
def test_run_uri_nsid_inactive(cijoe, device, be_opts, cli_args):
    """A namespace named in the URI that is not active is refused"""

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    nsid = cijoe_config_inactive_nsid(device)
    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern read --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} {homi_arg}"
        f" '{device['uri']}/?nsid={nsid}'"
    )
    assert err, f"ran against an inactive namespace: {state.output()}"


@pytest.mark.parametrize("completion", ["cb", "reap"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_polled_stop_continue(cijoe, device, be_opts, cli_args, completion):
    """A polled run that is stopped and continued still ends with its result

    With --poll_io, io_uring_peek_cqe() enters the kernel, and a signal makes it
    return -EINTR without a completion. The run is stopped and continued 20
    times; a poke or a reap reading the completion that is not there ends it
    with SIGSEGV.
    """

    if be_opts["be"] not in ("io_uring", "io_uring_bdev", "io_uring_cmd"):
        pytest.skip(reason="Only io_uring polls for completions with --poll_io")

    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern randread --qdepth 32 --iosize 4096 --runtime 3"
        f" --cpumask 0x1 --poll_io 1 --direct --completion {completion}"
        f" --be {be_opts['be']} {device['uri']}"
        " > /tmp/xnvme-perf-polled.out 2>&1 & pid=$!;"
        " for i in $(seq 20); do sleep 0.1; kill -STOP $pid; kill -CONT $pid; done;"
        " wait $pid; rc=$?; cat /tmp/xnvme-perf-polled.out; exit $rc"
    )
    assert not err, state.output()

    total = [line.split() for line in state.output().splitlines() if "Total:" in line]
    if total and float(total[-1][1]) == 0:
        pytest.skip(reason="No polled I/O completed; the device has no poll queues")


@pytest.mark.parametrize(
    "nqueues,extra", [(1, ""), (2, ""), (1, "--sq-hostmem"), (2, "--sq-hostmem")]
)
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_hip_run(cijoe, device, be_opts, cli_args, nqueues, extra):
    """hip-run completes every command on 'nqueues' queues of the device, created
    with the queue options in 'extra', as a client of a HOMI server where one runs"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="hip-run needs the upcie-hip backend")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme perf-storage hip-run --iopattern randread --qdepth 32 --iosize 4096 --runtime 2"
        f" --nqueues {nqueues} {extra} --be upcie-hip {homi_arg} {device['uri']}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()

    rows = [
        line.split()
        for line in state.output().splitlines()
        if line.strip().startswith(device["uri"])
    ]
    assert rows, state.output()
    assert rows[0][-1] == "0", state.output()
    assert float(rows[0][-3]) > 0, state.output()


@pytest.mark.parametrize(
    "nqueues,extra", [(1, ""), (2, ""), (1, "--sq-hostmem"), (2, "--sq-hostmem")]
)
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_hip_verify(cijoe, device, be_opts, cli_args, nqueues, extra):
    """hip-verify writes a pattern through 'nqueues' queues of the device, created
    with the queue options in 'extra', reads it back and finds it intact, as a
    client of a HOMI server where one runs"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="hip-verify needs the upcie-hip backend")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme perf-storage hip-verify --qdepth 32 --iosize 4096 --nqueues {nqueues} {extra}"
        f" --be upcie-hip {homi_arg} {device['uri']}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    assert not err, state.output()


@pytest.mark.parametrize("fd", ["999", "4294967296"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_dmabuf_fd_not_a_dmabuf(cijoe, device, be_opts, cli_args, fd):
    """--dmabuf-fd names no dma-buf, or no file descriptor: the run fails"""

    # Descriptor 999 is not open; the shell of the Windows job has no /dev/null to redirect
    err, state = cijoe.run(
        f"xnvme perf-storage run --iopattern read --qdepth 32 --iosize 4096 --runtime 1"
        f" --cpumask 0x1 --be {be_opts['be']} --dmabuf-fd {fd} --dmabuf-kind host"
        f" {device['uri']}"
    )
    assert err, f"ran with --dmabuf-fd {fd}"
    assert "--dmabuf-fd" in state.output()
    if fd == "4294967296":
        assert "INT_MAX" in state.output()


# Each case: the arguments describing a dma-buf, and what the error message names. The
# descriptors are not open: the description is checked before the dma-buf.
_DMABUF_DESC_ERRORS = {
    "no-kind": ("--dmabuf-fd 999", "--dmabuf-kind"),
    "kind-without-fd": ("--dmabuf-kind host", "describe --dmabuf-fd"),
    "owner-without-fd": ("--dmabuf-owner 0000:81:00.0", "describe --dmabuf-fd"),
    "unknown-kind": ("--dmabuf-fd 999 --dmabuf-kind gpu", "'host' or 'device'"),
    "device-without-owner": (
        "--dmabuf-fd 999 --dmabuf-kind device",
        "needs --dmabuf-owner",
    ),
    "host-with-owner": (
        "--dmabuf-fd 999 --dmabuf-kind host --dmabuf-owner 0000:81:00.0",
        "is for --dmabuf-kind 'device'",
    ),
    "owner-short": (
        "--dmabuf-fd 999 --dmabuf-kind device --dmabuf-owner 81:00.0",
        "dddd:bb:dd.f",
    ),
    "owner-device-out-of-range": (
        "--dmabuf-fd 999 --dmabuf-kind device --dmabuf-owner 0000:81:20.0",
        "dddd:bb:dd.f",
    ),
    "owner-zero": (
        "--dmabuf-fd 999 --dmabuf-kind device --dmabuf-owner 0000:00:00.0",
        "dddd:bb:dd.f",
    ),
}


@pytest.mark.parametrize(
    "command", ["perf-storage run", "perf-buf register", "perf-buf lookup"]
)
@pytest.mark.parametrize("case", list(_DMABUF_DESC_ERRORS))
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_dmabuf_desc_errors(cijoe, device, be_opts, cli_args, command, case):
    """--dmabuf-kind and --dmabuf-owner that do not describe --dmabuf-fd: the command fails"""

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for --dmabuf-fd first")
    if command == "perf-storage run" and be_opts["be"] == "io_uring_dmabuf":
        pytest.skip(
            reason="io_uring_dmabuf's payloads are its own; --dmabuf-fd fails first"
        )

    args, expected = _DMABUF_DESC_ERRORS[case]
    if command == "perf-storage run":
        args = (
            "--iopattern read --qdepth 32 --iosize 4096 --runtime 1 --cpumask 0x1"
            f" {args}"
        )
    elif "--dmabuf-fd" not in args:
        args = f"--mib 2 {args}"
    err, state = cijoe.run(
        f"xnvme {command} {device['uri']} --be {be_opts['be']} {args}"
    )
    assert err, f"ran with {args}"
    assert expected in state.output(), state.output()


# Each case: the arguments, the size of a regular file inherited as descriptor 3 (0 for none),
# and what the error message names.
_DMABUF_FD_ERRORS = {
    "host-bounce": (
        "--iosize 4096 --dmabuf-fd 999 --dmabuf-kind host --buf-host-bounce",
        0,
        "--buf-host-bounce",
    ),
    "not-whole-pages": (
        "--iosize 4096 --dmabuf-fd 3 --dmabuf-kind host",
        4097,
        "whole pages",
    ),
    "smaller-than-a-slice": (
        "--iosize 8192 --dmabuf-fd 3 --dmabuf-kind host",
        4096,
        "whole pages",
    ),
}


@pytest.mark.parametrize("case", list(_DMABUF_FD_ERRORS))
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_run_dmabuf_fd_errors(cijoe, device, be_opts, cli_args, case):
    """--dmabuf-fd with --buf-host-bounce, or of a size that is not whole pages of at least a
    slice: the run fails"""

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for --dmabuf-fd first")
    if be_opts["be"] == "io_uring_dmabuf":
        pytest.skip(
            reason="io_uring_dmabuf's payloads are its own; --dmabuf-fd fails first"
        )

    args, nbytes, expected = _DMABUF_FD_ERRORS[case]
    cmd = (
        f"xnvme perf-storage run --iopattern read --qdepth 32 --runtime 1 --cpumask 0x1"
        f" --be {be_opts['be']} {args} {device['uri']}"
    )
    if nbytes:
        # lseek() takes a regular file's size as it takes a dma-buf's
        cmd = (
            f"f=$(mktemp) && truncate -s {nbytes} $f && {cmd} 3<$f;"
            " rc=$?; rm -f $f; exit $rc"
        )

    err, state = cijoe.run(cmd)
    assert err, f"ran with {args}"
    assert expected in state.output(), state.output()


# Creates a udmabuf over a memfd and runs the command of its arguments, with @FD@
# replaced by the number of the dma-buf, which the command inherits.
_UDMABUF_RUN_PY = r"""
import fcntl, os, struct, subprocess, sys

nbytes = 2 * 1024 * 1024
memfd = os.memfd_create("perf-dmabuf", os.MFD_ALLOW_SEALING)
os.ftruncate(memfd, nbytes)
fcntl.fcntl(memfd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK)
udev = os.open("/dev/udmabuf", os.O_RDWR)
create = bytearray(struct.pack("<IIQQ", memfd, 0x01, 0, nbytes))
dmabuf = fcntl.ioctl(udev, 0x40187542, create, True)  # UDMABUF_CREATE
args = [arg.replace("@FD@", str(dmabuf)) for arg in sys.argv[1:]]
sys.exit(subprocess.run(args, pass_fds=(dmabuf,)).returncode)
"""


def _run_dmabuf_fd(cijoe, device, be_opts, iopattern, iosize):
    """Runs I/O of iosize with its payloads in slices of a udmabuf and checks the totals

    Host memory through udmabuf, so no GPU is needed, but dmabuf_import is: without
    it the upcie interface registers no udmabuf.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="xnvme_buf_register_dmabuf() of host memory is upcie's")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    if iosize == "lba":
        err, state = cijoe.run(
            f"xnvme info {device['uri']} --be {be_opts['be']} {homi_arg}"
        )
        assert not err, state.output()
        lba = [
            line.split()
            for line in state.output().splitlines()
            if "lba_nbytes:" in line
        ]
        assert lba, state.output()
        iosize = lba[0][1]
        if int(iosize) >= 4096:
            pytest.skip(reason=f"An LBA of {iosize} bytes is no smaller than a page")
    # Four queues on one device: four jobs, which register the dma-buf four times and
    # each take a slice of their own
    script = base64.b64encode(_UDMABUF_RUN_PY.encode()).decode()
    err, state = cijoe.run(
        f"echo {script} | base64 -d > /tmp/xnvme-perf-udmabuf.py"
        f" && python3 /tmp/xnvme-perf-udmabuf.py xnvme perf-storage run"
        f" --iopattern {iopattern} --qdepth 32 --iosize {iosize} --runtime 3 --cpumask 0x1"
        f" --nqueues 4 --be {be_opts['be']} {homi_arg} --dmabuf-fd @FD@ --dmabuf-kind host"
        f" {device['uri']}"
    )
    assert not err, state.output()
    assert "payloads in dma-buf" in state.output()
    assert "slices of 4096 bytes" in state.output()

    # Total: <IOPS> <MiB/s> <failed>
    total = [line.split() for line in state.output().splitlines() if "Total:" in line]
    assert total, state.output()
    assert float(total[-1][1]) > 0, "completed no I/O"
    assert int(total[-1][3]) == 0, "I/O failed"

    # The CPU cannot access the payloads, so their node and page size are not known
    lines = state.output().splitlines()
    heads = [i for i, line in enumerate(lines) if line.strip() == "NUMA locality"]
    assert heads, state.output()
    rows = [line.split() for line in lines[heads[-1] + 2 : heads[-1] + 6]]
    assert len(rows) == 4, state.output()
    for row in rows:
        assert row[-2:] == ["-", "-"], state.output()


@pytest.mark.parametrize("iopattern", ["randread", "randwrite"])
@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_run_dmabuf_fd(cijoe, device, be_opts, cli_args, iopattern):
    """I/O with its payloads in slices of an inherited dma-buf"""

    _run_dmabuf_fd(cijoe, device, be_opts, iopattern, "4096")


@pytest.mark.parametrize("iopattern", ["randread", "randwrite"])
@xnvme_parametrize(labels=["second_ctrlr"], opts=["be"])
def test_run_dmabuf_fd_lba(cijoe, device, be_opts, cli_args, iopattern):
    """I/O of one LBA in slices of a dma-buf, a page apart where the LBA is smaller

    The second controller of the rig 'second-controller' has 512-byte LBAs.
    """

    _run_dmabuf_fd(cijoe, device, be_opts, iopattern, "lba")


@pytest.mark.parametrize("count", ["0", "4294967296"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_register_count_zero(cijoe, device, be_opts, cli_args, count):
    """'perf-buf register' fails for a --count of 0 or above UINT32_MAX"""

    err, state = cijoe.run(
        f"xnvme perf-buf register {device['uri']} --be {be_opts['be']}"
        f" --dmabuf-fd 999 --dmabuf-kind host --count {count}"
    )
    assert err, f"timed --count {count} registrations"
    assert "--count" in state.output()


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_perf_buf_register(cijoe, device, be_opts, cli_args):
    """'perf-buf register' times registering an inherited dma-buf and unregistering it

    Host memory through udmabuf, as for test_run_dmabuf_fd.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="xnvme_buf_register_dmabuf() of host memory is upcie's")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    script = base64.b64encode(_UDMABUF_RUN_PY.encode()).decode()
    err, state = cijoe.run(
        f"echo {script} | base64 -d > /tmp/xnvme-perf-udmabuf.py"
        f" && python3 /tmp/xnvme-perf-udmabuf.py xnvme perf-buf register {device['uri']}"
        f" --be {be_opts['be']} {homi_arg} --dmabuf-fd @FD@ --dmabuf-kind host --count 16"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_register"]
    assert result["count"] == 16, state.output()
    assert result["dmabuf_nbytes"] == 2 * 1024 * 1024, state.output()
    assert result["first_register_usecs"] > 0, state.output()
    assert result["first_unregister_usecs"] > 0, state.output()
    for name in ("register_usecs", "unregister_usecs"):
        usecs = result[name]
        assert 0 < usecs["min"] <= usecs["median"] <= usecs["max"], state.output()


def _check_times(result, names, count, output):
    """The times 'perf-buf' prints of a pair of calls, such as register and unregister"""

    for name in names:
        assert result[f"first_{name}_usecs"] >= 0, output
        usecs = result[f"{name}_usecs"]
        assert 0 <= usecs["min"] <= usecs["median"] <= usecs["max"], output


@pytest.mark.parametrize(
    "args",
    [
        "--count 2",
        "--mib 2 --dmabuf-fd 999 --dmabuf-kind host",
        "--mib 2,,4",
        "--mib 0",
        "--mib 2,x",
        "--mib 3 --huge 2M",
        "--mib 2 --huge 4M",
        "--huge 2M --dmabuf-fd 999 --dmabuf-kind host",
        "--dmabuf-fd 999 --dmabuf-kind host --cpulist 0",
    ],
)
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_register_host_args(cijoe, device, be_opts, cli_args, args):
    """'perf-buf register' fails, before opening the device, for arguments it cannot use"""

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for register")

    err, state = cijoe.run(
        f"xnvme perf-buf register {device['uri']} --be {be_opts['be']} {args}"
    )
    assert err, f"registered with {args}"
    assert "Invalid argument" in state.output(), state.output()


def _on_vfio_pci(cijoe, device):
    uri = device["uri"]
    err, state = cijoe.run(
        f"sh -c 'basename $(readlink -f /sys/bus/pci/devices/{uri}/driver)'"
    )
    return not err and "vfio-pci" in state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_register_host(cijoe, device, be_opts, cli_args):
    """'perf-buf register --mib' times registering host memory of base pages

    For each size, on memory faulted in before the first registration, and on memory
    mapped afresh and untouched for each. SPDK, and upcie on uio_pci_generic, register
    only hugetlb pages, which test_perf_buf_register_host_huge covers.
    """

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for register")

    if be_opts["be"] == "spdk":
        pytest.skip(
            reason="SPDK registers hugetlb memory; see test_perf_buf_register_host_huge"
        )

    if be_opts["be"] == "upcie" and not _on_vfio_pci(cijoe, device):
        pytest.skip(
            reason="uPCIe on uio_pci_generic registers hugetlb memory only; see"
            " test_perf_buf_register_host_huge"
        )

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf register {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --mib 2,4 --count 4"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_register"]
    assert result["count"] == 4, state.output()
    assert [size["nbytes"] for size in result["sizes"]] == [2 << 20, 4 << 20]
    for size in result["sizes"]:
        for case in ("faulted", "untouched"):
            _check_times(size[case], ("register", "unregister"), 4, state.output())


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_register_host_huge(cijoe, device, be_opts, cli_args):
    """'perf-buf register --mib --huge 2M' times registering host memory of hugetlb pages

    Skipped where the guest has no free hugetlb pages of 2 MiB left for it.
    """

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for register")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf register {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --mib 4 --huge 2M --count 2"
    )
    if err and "Cannot allocate memory" in state.output():
        pytest.skip(reason="No free hugetlb pages of 2 MiB")
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_register"]
    assert result["page_nbytes"] == 2 << 20, state.output()
    assert [size["nbytes"] for size in result["sizes"]] == [4 << 20]
    for case in ("faulted", "untouched"):
        _check_times(
            result["sizes"][0][case], ("register", "unregister"), 2, state.output()
        )


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_heap(cijoe, device, be_opts, cli_args):
    """'perf-buf heap' times opening the device with a host heap of each size, and closing it"""

    if be_opts["be"] != "upcie":
        pytest.skip(reason="The host heap is upcie's")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf heap {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --mib 64,128 --count 2"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_heap"]
    assert result["count"] == 2, state.output()
    sizes = result["sizes"]
    assert [size["host_heap_nbytes"] for size in sizes] == [64 << 20, 128 << 20]
    for size in sizes:
        _check_times(size, ("open", "close"), 2, state.output())


def _check_lookups(result, output):
    """The times 'perf-buf lookup' prints of the memory it looked up in"""

    assert result["first_lookup_nsecs"] > 0, output
    nsecs = result["lookup_nsecs"]
    assert 0 < nsecs["min"] <= nsecs["median"] <= nsecs["max"], output


@pytest.mark.parametrize(
    "args",
    [
        "--count 2",
        "--count 0 --mib 2",
        "--mib 2 --dmabuf-fd 999 --dmabuf-kind host",
        "--mib 0",
        "--mib 3 --huge 2M",
        "--huge 2M --dmabuf-fd 999 --dmabuf-kind host",
    ],
)
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_lookup_args(cijoe, device, be_opts, cli_args, args):
    """'perf-buf lookup' fails, before opening the device, for arguments it cannot use"""

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for lookup")

    err, state = cijoe.run(
        f"xnvme perf-buf lookup {device['uri']} --be {be_opts['be']} {args}"
    )
    assert err, f"looked up with {args}"
    assert "Invalid argument" in state.output(), state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_lookup(cijoe, device, be_opts, cli_args):
    """'perf-buf lookup --mib --huge 2M' times looking up heap and registered memory

    Backends that translate no addresses return -ENOSYS. Skipped where the guest has
    no free hugetlb pages of 2 MiB left for it.
    """

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for lookup")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf lookup {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --mib 2,4 --huge 2M --count 4"
    )
    if be_opts["be"] not in ("upcie", "upcie-cuda", "upcie-hip", "libvfn", "spdk"):
        assert err, state.output()
        assert "Function not implemented" in state.output(), state.output()
        return
    if err and "Cannot allocate memory" in state.output():
        pytest.skip(reason="No free hugetlb pages of 2 MiB")
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_lookup"]
    assert result["count"] == 4, state.output()
    assert result["batch"] == 1024, state.output()
    assert result["heap"]["nbytes"] == 2 << 20, state.output()
    _check_lookups(result["heap"], state.output())
    assert result["page_nbytes"] == 2 << 20, state.output()
    assert [size["nbytes"] for size in result["sizes"]] == [2 << 20, 4 << 20]
    for size in result["sizes"]:
        _check_lookups(size, state.output())


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_perf_buf_lookup_dmabuf(cijoe, device, be_opts, cli_args):
    """'perf-buf lookup --dmabuf-fd' times looking up an inherited dma-buf

    Host memory through udmabuf, as for test_perf_buf_register.
    """

    if be_opts["be"] != "upcie":
        pytest.skip(reason="xnvme_buf_register_dmabuf() of host memory is upcie's")

    err, _ = cijoe.run("test -c /dev/udmabuf && test -c /dev/dmabuf_import")
    if err:
        pytest.skip(reason="Requires /dev/udmabuf and the dmabuf_import module")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    script = base64.b64encode(_UDMABUF_RUN_PY.encode()).decode()
    err, state = cijoe.run(
        f"echo {script} | base64 -d > /tmp/xnvme-perf-udmabuf.py"
        f" && python3 /tmp/xnvme-perf-udmabuf.py xnvme perf-buf lookup {device['uri']}"
        f" --be {be_opts['be']} {homi_arg} --dmabuf-fd @FD@ --dmabuf-kind host --count 16"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_lookup"]
    assert result["count"] == 16, state.output()
    _check_lookups(result["heap"], state.output())
    assert result["dmabuf"]["nbytes"] == 2 * 1024 * 1024, state.output()
    _check_lookups(result["dmabuf"], state.output())


@pytest.mark.parametrize("command", ["register --mib 2", "lookup --mib 2 --huge 2M"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_cpulist(cijoe, device, be_opts, cli_args, command):
    """'perf-buf register' and 'lookup' with --cpulist time on a thread per CPU listed

    Skipped where the guest has no free hugetlb pages of 2 MiB left for it.
    """

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for register and lookup")
    if command.startswith("register") and be_opts["be"] == "spdk":
        pytest.skip(reason="SPDK registers hugetlb memory only")
    if command.startswith("register") and be_opts["be"] == "upcie":
        if not _on_vfio_pci(cijoe, device):
            pytest.skip(reason="uPCIe on uio_pci_generic registers hugetlb memory only")
    if command.startswith("lookup") and be_opts["be"] not in (
        "upcie",
        "libvfn",
        "spdk",
    ):
        pytest.skip(reason="The backend translates no addresses")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf {command} {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --count 4 --cpulist 0,1"
    )
    if err and "Cannot allocate memory" in state.output():
        pytest.skip(reason="No free hugetlb pages of 2 MiB")
    assert not err, state.output()

    name = command.split()[0]
    result = yaml.safe_load(state.output())[f"xnvme_perf_buf_{name}"]
    assert result["nthreads"] == 2, state.output()
    if name == "register":
        for case in ("faulted", "untouched"):
            _check_times(
                result["sizes"][0][case], ("register", "unregister"), 4, state.output()
            )
    else:
        _check_lookups(result["heap"], state.output())
        _check_lookups(result["sizes"][0], state.output())


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_alloc(cijoe, device, be_opts, cli_args):
    """'perf-buf alloc' holds 1100 buffers on each of two threads, and frees them

    More than the 1024 regions a uPCIe server allows a client: a client of HOMI, or a
    process serving its own controllers, suballocates its buffers from chunks of the heap.
    """

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for alloc")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""
    err, state = cijoe.run(
        f"xnvme perf-buf alloc {device['uri']} --be {be_opts['be']} {homi_arg}"
        " --count 1099 --cpulist 0,1"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_buf_alloc"]
    assert result["nbytes"] == 4096, state.output()
    assert result["count"] == 1099, state.output()
    assert result["nthreads"] == 2, state.output()
    _check_times(result, ("alloc", "free"), 1099, state.output())


@pytest.mark.parametrize("args", ["--count 0", "--iosize 0", "--cpulist 99999"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_buf_alloc_args(cijoe, device, be_opts, cli_args, args):
    """'perf-buf alloc' fails, before opening the device, for arguments it cannot use"""

    if get_osname() != "linux":
        pytest.skip(reason="Other platforms return -ENOTSUP for alloc")

    err, state = cijoe.run(
        f"xnvme perf-buf alloc {device['uri']} --be {be_opts['be']} {args}"
    )
    assert err, f"allocated with {args}"
    assert "Invalid argument" in state.output(), state.output()


def _perf_mediate_skip(cijoe, device, be_opts, opens=True):
    """Skip unless 'xnvme perf-mediate' is built, on x86_64 with upcie, and, when
    opens, can open the device: on vfio-pci with /dev/iommu and no HOMI server"""

    if get_osname() != "linux" or be_opts["be"] != "upcie":
        pytest.skip(reason="perf-mediate drives the NVMe driver of the upcie backend")
    err, state = cijoe.run("uname -m")
    if err or state.output().strip() != "x86_64":
        pytest.skip(reason="perf-mediate is built on x86_64 only")
    if not opens:
        return
    if get_homi_id():
        pytest.skip(reason="A HOMI server holds the controller")
    if not _on_vfio_pci(cijoe, device):
        pytest.skip(reason="perf-mediate opens a controller on vfio-pci")
    err, _ = cijoe.run("test -c /dev/iommu")
    if err:
        pytest.skip(reason="perf-mediate maps through an iommufd")


@pytest.mark.parametrize("mode", ["direct", "mediate"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_mediate(cijoe, device, be_opts, cli_args, mode):
    """'perf-mediate' reads at random LBAs, directly or through a server thread, and
    waits --pace-ns after each polling pass that did work"""

    _perf_mediate_skip(cijoe, device, be_opts)

    cpulist = "0,1" if mode == "mediate" else "1"
    err, state = cijoe.run(
        f"xnvme perf-mediate {mode} {device['uri']} --cpulist {cpulist}"
        " --qdepth 8 --runtime 1 --pace-ns 1000"
    )
    assert not err, state.output()

    result = yaml.safe_load(state.output())["xnvme_perf_mediate"]
    assert result["mode"] == mode, state.output()
    assert result["nclients"] == 1, state.output()
    assert result["client_cpus"] == [1], state.output()
    assert result["server_cpu"] == (0 if mode == "mediate" else -1), state.output()
    assert result["pace_ns"] == 1000, state.output()
    assert result["iops"] > 0, state.output()
    assert result["errors"] == 0, state.output()
    assert [c["bdf"] for c in result["controllers"]] == [device["uri"]]


@pytest.mark.parametrize(
    "args",
    [
        "--iosize 100",
        "--iosize 1048576",
        "--qdepth 0",
        "--qdepth 513",
        "--runtime 0",
        "--cpulist 1",
    ],
)
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_perf_mediate_args(cijoe, device, be_opts, cli_args, args):
    """'perf-mediate' fails, before opening a controller, for arguments it cannot use"""

    _perf_mediate_skip(cijoe, device, be_opts, opens=False)

    mode = "mediate" if args.startswith("--cpulist") else "direct"
    err, state = cijoe.run(f"xnvme perf-mediate {mode} {device['uri']} {args}")
    assert err, f"ran with {args}"
    assert "Invalid argument" in state.output(), state.output()


@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_hip_run_qdepth_past_the_region_returns_einval(
    cijoe, device, be_opts, cli_args
):
    """xnvme_hip_queue_create() returns -EINVAL for a GPU-issued queue of 2048
    commands, more than the 2047 its region of the queue pool holds"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="hip-run needs the upcie-hip backend")

    homi_id = get_homi_id()
    homi_arg = f"--homi-id {homi_id}" if homi_id else ""

    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme perf-storage hip-run --iopattern randread --qdepth 2048 --iosize 4096 --runtime 1"
        f" --be upcie-hip {homi_arg} {device['uri']}"
    )
    assert err, "hip-run succeeded with a queue deeper than its region"
    assert "queue_create()': {errno: -22" in state.output(), state.output()


@pytest.mark.parametrize("extra", ["", "--sq-hostmem"])
@xnvme_parametrize(labels=["nvm"], opts=["be"])
def test_hip_run_served_sq_past_a_gpu_page(cijoe, device, be_opts, cli_args, extra):
    """xnvme_hip_queue_create() returns -ERANGE for a served queue of 128
    commands, whose SQ of 8256 bytes spans two GPU pages of 4 KiB, unless the
    queue options in 'extra' put the SQ in host memory"""

    if be_opts["be"] != "upcie-hip":
        pytest.skip(reason="hip-run needs the upcie-hip backend")

    # Without a server, the limit is the IOVA contiguity of the queue memory,
    # which depends on the machine
    homi_id = get_homi_id()
    if not homi_id:
        pytest.skip(reason="needs --homi-id: only a served queue must fit a GPU page")

    err, state = cijoe.run(
        "timeout 600 "
        f"xnvme perf-storage hip-run --iopattern randread --qdepth 128 --iosize 4096 --runtime 1"
        f" {extra} --be upcie-hip --homi-id {homi_id} {device['uri']}"
    )
    skip_if_gpu_doorbells_unsupported(err, state)
    if extra:
        assert not err, state.output()
    else:
        assert err, "hip-run succeeded with a served SQ spanning GPU pages"
        assert "queue_create()': {errno: -34" in state.output(), state.output()
