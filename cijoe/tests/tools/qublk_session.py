"""
qublk session-helper
====================

qublk is a blocking daemon; it serves a ublk block-device until signalled. Exercising it
therefore cannot be done by running a command and inspecting its status, the way the
one-shot command-line tools are tested. Instead, each test-case runs a single shell
session which launches qublk in the background, waits for the block-device to appear,
runs a payload against it, and tears it down with SIGTERM. Not SIGINT: a background job
of a non-interactive shell starts with SIGINT ignored, and qublk blocks SIGINT and
SIGTERM for sigwait() only after it has opened the device, so a SIGINT sent while
qublk still opens the device is discarded and qublk goes on to serve.

* qublk_session(cijoe, uri, be, payload, ...): run 'payload' against a served device

* qublk_teardown(cijoe, mountpoint): remove leftovers from a failed test-case

* answers_read(node): shell lines that end the session unless a read of 'node' completes

* require_cuse(cijoe): skip unless the CUSE ioctl mimic can actually be used

* is_userspace_nvme(be): whether qublk serves the CUSE ioctl mimic on 'be' at all

* reject_at_setup(cijoe, device, be_opts, phrase): expect 'xnvme qublk serve' to fail at setup

* is_gpu_be(be): whether qublk fails on 'be' for allocating GPU memory

* passes_nvme(be_opts): whether the combination carries NVMe commands to the device

* oncs(cijoe, uri, be_opts): whether the controller lists Dataset Management and
  Write Zeroes in ONCS

Three things the session-script must get right, each of which has bitten before:

* The lines are joined by newline, not by ';'. The background launch already ends in
  '&', and a ';' following it is a shell syntax error.

* The qublk log goes to a mktemp path. A fixed path in /tmp breaks the next run as soon
  as one is left behind by another user.

* The payload runs in a subshell with 'set -e', so the first failing line decides the
  status. Without it a multi-line payload would report only its last line, and e.g. a
  failed mkfs followed by a successful mount would pass. The subshell keeps 'set -e'
  away from the teardown, which must run regardless.
"""

import re

import pytest

UBLK_NODE = "/dev/ublkb0"
UBLK_CONTROL = "/dev/ublk-control"
UBLK_NVME = f"{UBLK_NODE}-nvme"

DEFAULT_TIMEOUT_TICKS = 50  # 0.2s each, so 10s for the block-device to appear


def require_ublk(cijoe):
    """
    Skip unless ublk can actually be used

    qublk needs root and the 'ublk_drv' module. Neither is available in the unprivileged
    containers running the ramdisk test-suite, and those select on the 'ramdisk' keyword,
    which matches the ramdisk-backend parametrization of these very test-cases. Without
    this guard they would be collected there and fail for reasons having nothing to do
    with qublk.
    """

    err, _ = cijoe.run("test $(id -u) -eq 0")
    if err:
        pytest.skip("qublk requires root")

    cijoe.run("modprobe ublk_drv 2>/dev/null || true")

    err, _ = cijoe.run(f"test -c {UBLK_CONTROL}")
    if err:
        pytest.skip(f"qublk requires the ublk_drv module ({UBLK_CONTROL} is absent)")


def require_cuse(cijoe):
    """
    Skip unless qublk's CUSE ioctl mimic (on by default for a device on a
    user-space NVMe driver; --no-cuse disables it) can actually come up

    Root is already covered by require_ublk(); this only adds the 'cuse'
    module, whose absence would otherwise make the -nvme device silently
    never appear rather than failing the test-case with a clear reason.
    """

    cijoe.run("modprobe cuse 2>/dev/null || true")

    err, _ = cijoe.run("test -c /dev/cuse")
    if err:
        pytest.skip("qublk's CUSE mimic requires /dev/cuse (modprobe cuse)")


GPU_RUNTIMES = ("cuda", "hip", "opencl")


def is_gpu_be(be):
    """Whether 'be' is named after a GPU runtime; qublk fails on such a backend"""

    return any(runtime in be for runtime in GPU_RUNTIMES)


def reject_at_setup(cijoe, device, be_opts, phrase, uri=None, args=""):
    """Run 'xnvme qublk serve' where it must fail at setup; expect 'phrase' in its output"""

    # The error comes before ADD_DEV, so a correct qublk exits on its own
    # and the session need not wait for a device. A qublk that wrongly went
    # on to serve is not signalled: on a GPU backend it may not complete
    # reads, and a signal then hangs it until reboot; see answers_read()
    script = "\n".join(
        [
            "set -u",
            "modprobe ublk_drv || echo MODPROBE-FAILED",
            f"if [ -b {UBLK_NODE} ]; then echo PREEXISTING-DEVICE; exit 1; fi",
            "log=$(mktemp)",
            'trap "rm -f $log" EXIT',
            f"xnvme qublk serve {uri or device['uri']} "
            f"--be {be_opts['be']} --dev-id 0 {args} < /dev/null > $log 2>&1 &",
            "pid=$!",
            "for i in $(seq 1 50); do kill -0 $pid 2>/dev/null || break; sleep 0.2; done",
            "if kill -0 $pid 2>/dev/null; then echo SERVE-TIMED-OUT; cat $log; exit 1; fi",
            "wait $pid",
            "rc=$?",
            "if [ $rc -eq 0 ]; then echo SERVE-PASSED; rc=1; else rc=0; fi",
            f'grep -q "{phrase}" $log || {{ echo MISSING-REJECTION; rc=1; }}',
            f"if [ -b {UBLK_NODE} ]; then echo LEFTOVER-DEVICE; rc=1; fi",
            "cat $log",
            "exit $rc",
        ]
    )
    # As in qublk_session(): a quoted URI must survive the outer quoting
    escaped = script.replace("'", "'\\''")
    err, state = cijoe.run(f"bash -c '{escaped}'")
    assert not err, state.output()


def is_userspace_nvme(be):
    """
    Whether 'be' is one of xNVMe's user-space NVMe drivers, PCIe or fabrics

    xnvme_cuse_start() declines every other backend: a kernel-managed NVMe
    device already has /dev/nvme<X>n<Y> and /dev/ng<X>n<Y>, and anything else
    has no NVMe interface to mimic. So only these get /dev/ublkb<N>-nvme.
    """

    return be in ("spdk", "libvfn", "rdma") or be.startswith("upcie")


def passes_nvme(be_opts):
    """Whether the combination carries NVMe commands verbatim; see backend_passes_nvme() in qublk"""

    if be_opts["async"] in ("io_uring_cmd", "spdk", "libvfn", "upcie"):
        return True

    if be_opts["async"] in ("emu", "thrpool"):
        return be_opts["sync"] in ("nvme", "spdk", "libvfn", "upcie")

    return False


def oncs(cijoe, uri, be_opts):
    """
    Whether the controller behind 'uri' lists Dataset Management and Write
    Zeroes in ONCS, as (dsm, write_zeroes), asked with the same URI and --be
    as qublk opens it; call it only for a combination passes_nvme() accepts
    """

    err, state = cijoe.run(f"xnvme test adm idfy-ctrlr {uri} --be {be_opts['be']}")
    assert not err, f"idfy-ctrlr failed, so ONCS is unknown: {state.output()}"

    # ONCS prints as a flow mapping of its fields, NVMDSMSV and NVMWZSV among them
    flags = re.findall(r"\b(nvmdsmsv|nvmwzsv): (0x[0-9a-f]+)\b", state.output())
    found = {name: bool(int(value, 16)) for name, value in flags}
    missing = [name for name in ("nvmdsmsv", "nvmwzsv") if name not in found]
    assert not missing, f"idfy-ctrlr output lacks the ONCS field(s) {missing}"

    return found["nvmdsmsv"], found["nvmwzsv"]


def require_mkfs_xfs(cijoe):
    """Skip unless mkfs.xfs is available; the fs-level cases format with XFS"""

    err, _ = cijoe.run("command -v mkfs.xfs")
    if err:
        pytest.skip("the filesystem-level cases require mkfs.xfs (xfsprogs)")


def require_mkfs_btrfs(cijoe):
    """Skip unless mkfs.btrfs is available"""

    err, _ = cijoe.run("command -v mkfs.btrfs")
    if err:
        pytest.skip("the zoned filesystem-level case requires mkfs.btrfs (btrfs-progs)")


def require_fio(cijoe):
    """Skip unless fio is available"""

    err, _ = cijoe.run("command -v fio")
    if err:
        pytest.skip("this case requires fio")


def answers_read(node, ticks=DEFAULT_TIMEOUT_TICKS):
    """
    Produce the shell lines that end the session with UNANSWERED-READ and status 1,
    unless one direct read of 'node' completes within 'ticks' of 0.2s; they print $log
    and leave its removal to the script that created it

    A read that the server never completes sleeps uninterruptibly, and so does every
    later open of the node, since the kernel's partition scan holds the disk's
    open_mutex while it waits for a read of its own. Neither 'timeout' nor SIGKILL
    ends such a reader, so the read runs in the background and is polled. The reader
    is detached from the output of the session, which cijoe otherwise reads until the
    reader exits. A read that completes with an error counts as answered; the payload
    decides what an error means.

    The lines send the server no signal: with a request in flight that the server does
    not complete, SIGINT and SIGKILL both leave the server and its readers sleeping
    until the host is rebooted.
    """

    return [
        f"dd if={node} of=/dev/null bs=4096 count=1 iflag=direct > /dev/null 2>&1 &",
        "rd=$!",
        f"for i in $(seq 1 {ticks}); do kill -0 $rd 2>/dev/null || break; sleep 0.2; done",
        "if kill -0 $rd 2>/dev/null; then echo UNANSWERED-READ; cat $log; exit 1; fi",
    ]


def qublk_script(uri, be, args, payload, node=UBLK_NODE, nvme=None, mountpoint=None):
    """
    Produce the shell session serving 'node' from the given device

    'payload' is a list of shell lines run while the block-device is served; its exit status
    becomes the exit status of the session. When 'mountpoint' is given it is unmounted during
    teardown regardless of what the payload did. When 'nvme' is given, the readiness wait
    also covers that CUSE char-device, since a case whose payload touches it must not start
    running before it exists.
    """

    umount = [
        f"umount {mountpoint} 2>/dev/null || umount -l {mountpoint} 2>/dev/null || true"
    ]

    # The node appears before START_DEV returns; qublk says 'ready' after it
    ready_test = (
        f"[ -b {node} ]"
        + (f" && [ -c {nvme} ]" if nvme else "")
        + " && grep -q ' ready (Ctrl-C' $log"
    )
    missing_msg = "MISSING-DEVICE" if not nvme else "MISSING-DEVICE-OR-NVME"

    return "\n".join(
        [
            "set -u",
            "id -un",
            "modprobe ublk_drv || echo MODPROBE-FAILED",
            # A leftover device from a crashed run would satisfy the readiness
            # wait while the qublk under test got another id; refuse to start
            f"if [ -b {node} ]; then echo PREEXISTING-DEVICE; exit 1; fi",
            "log=$(mktemp)",
            'trap "rm -f $log" EXIT',
            f"xnvme qublk serve {uri} --be {be} --dev-id 0 {args} > $log 2>&1 &".replace(
                "  >", " >"
            ),
            "pid=$!",
            # The next test-case must not find this server still running
            "stop_server() {",
            "kill -TERM $pid 2>/dev/null",
            f"for i in $(seq 1 {DEFAULT_TIMEOUT_TICKS}); "
            "do kill -0 $pid 2>/dev/null || break; sleep 0.2; done",
            "if kill -0 $pid 2>/dev/null; then echo SERVER-STILL-RUNNING; fi",
            "}",
            f"for i in $(seq 1 {DEFAULT_TIMEOUT_TICKS}); "
            f"do {ready_test} && break; sleep 0.2; done",
            # A server whose node exists may not answer a read; qublk_teardown()
            # decides whether it gets a signal
            f"if ! {{ {ready_test}; }}; then echo {missing_msg}; cat $log; "
            f"[ -b {node} ] || stop_server; exit 1; fi",
            # A payload on a server that completes no read never returns
            *answers_read(node),
            "(",
            "set -e",
            *payload,
            ")",
            "rc=$?",
            *(umount if mountpoint else []),
            "kill -TERM $pid 2>/dev/null",
            "wait $pid",
            f"if [ -b {node} ]; then echo LEFTOVER-DEVICE; rc=1; fi",
            "cat $log",
            "exit $rc",
        ]
    )


def qublk_session(
    cijoe, uri, be, payload, args="", node=UBLK_NODE, nvme=None, mountpoint=None
):
    """Run 'payload' against the ublk block-device served by qublk"""

    script = qublk_script(
        uri, be, args, payload, node=node, nvme=nvme, mountpoint=mountpoint
    )
    # A payload line is free to contain a single quote (e.g. an awk program);
    # close the outer quoting, emit an escaped one, and reopen it
    escaped = script.replace("'", "'\\''")

    return cijoe.run(f"bash -c '{escaped}'")


def qublk_teardown(cijoe, mountpoint=None, node=UBLK_NODE):
    """Ensure a failed test-case does not leave a mount or a ublk device behind"""

    if mountpoint:
        cijoe.run(
            f"umount {mountpoint} 2>/dev/null || umount -l {mountpoint} 2>/dev/null || true"
        )

    # See answers_read() for why a server that does not answer gets no signal
    script = "\n".join(
        [
            "log=/dev/null",
            f"[ -b {node} ] || exit 0",
            *answers_read(node),
        ]
    )
    err, _ = cijoe.run(f"bash -c '{script}'")
    if err:
        pytest.exit(
            f"the qublk server of {node} does not complete a read; it is left running "
            "and the host needs attention before any other test-case can run",
            returncode=1,
        )

    cijoe.run("pkill -TERM -x xnvme-qublk || true")
    cijoe.run(f"for i in $(seq 1 25); do [ -b {node} ] || break; sleep 0.2; done")
