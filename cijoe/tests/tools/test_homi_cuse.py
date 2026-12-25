"""
homi exposes each PCIe-attached controller it holds as a CUSE ioctl mimic
under /dev/xnvme/<bdf> (on by default; --no-cuse disables it), backed by the
same lib/cuse/xnvme_cuse.c session qublk's /dev/ublkb<dev_id>-nvme uses. These
cases start a homi server directly (independent of --homi-id):
one sends the same identify-controller command through both nvme-cli and
xNVMe's own CLI, the other confirms that namespace-scoped ioctls are declined
on it, since homi holds a controller, not a namespace.
"""

import pytest

from ..conftest import (
    HomiServer,
    get_homi_id,
    get_osname,
    require_nvme_cli,
    xnvme_parametrize,
)

CUSE_BE = "nil"


def require_cuse(cijoe):
    """Skip unless homi's CUSE mimic (on by default; --no-cuse disables it) can come up"""

    # Linux-only (meson.build); homi also runs on FreeBSD (spdk), which has its own cuse.ko
    if get_osname() != "linux":
        pytest.skip("homi's CUSE mimic is Linux-only")

    cijoe.run("modprobe cuse 2>/dev/null || true")

    err, _ = cijoe.run("test -c /dev/cuse")
    if err:
        pytest.skip("homi's CUSE mimic requires /dev/cuse (modprobe cuse)")


@pytest.fixture(autouse=True)
def homi_cuse_cleanup(cijoe):
    """Skip when the CUSE mimic or nvme-cli are unusable; leave no primary behind"""

    require_cuse(cijoe)
    require_nvme_cli(cijoe)

    yield

    HomiServer.stop(cijoe)


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_idfy_ctrlr(cijoe, device, be_opts, cli_args):
    if not be_opts.get("homi"):
        pytest.skip(f"{be_opts['be']} cannot share a controller")

    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"))

    ctl = f"/dev/xnvme/{device['uri']}"

    err, _ = cijoe.run(f"test -c {ctl}")
    assert not err

    err, _ = cijoe.run(f"nvme id-ctrl {ctl}")
    assert not err

    err, _ = cijoe.run(f"xnvme test adm idfy-ctrlr {ctl} --be {CUSE_BE}")
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_decline_namespace_ioctls(cijoe, device, be_opts, cli_args):
    """homi holds a controller, not a namespace; namespace-scoped ioctls must fail on it"""

    if not be_opts.get("homi"):
        pytest.skip(f"{be_opts['be']} cannot share a controller")

    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"))

    ctl = f"/dev/xnvme/{device['uri']}"

    # NVME_IOCTL_ID: no namespace of its own to report one for
    err, _ = cijoe.run(f"nvme get-ns-id {ctl}")
    assert err

    # NVME_IOCTL_IO_CMD: no namespace of its own to read from
    err, _ = cijoe.run(f"nvme read {ctl} -n 1 -s 0 -c 0 -z 512 -o binary > /dev/null")
    assert err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_ioctls_alongside_served_clients(cijoe, device, be_opts, cli_args):
    """The server's heap takes CUSE ioctls and served clients' requests at the same time"""

    if not be_opts.get("homi"):
        pytest.skip(f"{be_opts['be']} cannot share a controller")
    if not get_homi_id():
        pytest.skip("needs --homi-id: the clients here are served by the server")

    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"))

    ctl = f"/dev/xnvme/{device['uri']}"

    # Two GPU clients at once must fit the GPU, and the default heap is 1 GiB each
    gpu = be_opts["be"] in ("upcie-cuda", "upcie-hip")
    heap = "--device-heap-size 268435456" if gpu else ""

    # Every ioctl bounces through a buffer from the server's heap, while one
    # client allocates buffers and another creates queues from the same heap;
    # the ioctls go on in batches, at least one, until both clients have ended
    identify = (
        f"xnvme test cuse-admin64-identify identify64 {ctl} --count 100 > /dev/null"
    )
    err, _ = cijoe.run(
        "set -e; "
        f"xnvme test buf buf_alloc_free_threads {cli_args} {heap} --count 2000 & bufs=$!; "
        f"xnvme test threads init_term {cli_args} {heap} --count 100 --qdepth 64"
        " & queues=$!; "
        f"( {identify}; while kill -0 $bufs 2>/dev/null || kill -0 $queues 2>/dev/null; do"
        f" {identify}; done ) & ioctls=$!; "
        "wait $ioctls; wait $bufs; wait $queues"
    )
    assert not err

    assert HomiServer.is_running(cijoe)

    err, _ = cijoe.run(f"nvme id-ctrl {ctl}")
    assert not err


@xnvme_parametrize(labels=["pcie"], opts=["be"])
def test_admin_ioctls_alongside_served_admin(cijoe, device, be_opts, cli_args):
    """
    A CUSE admin ioctl and a served client's admin command each get their own completion

    Both reach the controller's one admin queue, from different threads of the
    server. Get Features answers in the completion itself, so each side asks
    for a different feature and checks the answer against one taken alone.
    """

    if not be_opts.get("homi"):
        pytest.skip(f"{be_opts['be']} cannot share a controller")
    if not get_homi_id():
        pytest.skip("needs --homi-id: the clients here are served by the server")

    HomiServer.start(cijoe, be_opts["be"], be_opts.get("label"))

    ctl = f"/dev/xnvme/{device['uri']}"
    ioctl = f"xnvme test adm feature-get {ctl} --be {CUSE_BE} --fid 0x4"
    served = f"xnvme test adm feature-get {cli_args} --fid 0x7"

    # The served side issues three batches of 500 commands, and the ioctl side
    # issues batches of 500 ioctls, at least one, until the served side has
    # ended. Each process fails on an answer that differs from its first, and
    # each batch must print what the command alone prints
    served_batch = (
        f'out=$({served} --count 500) && test "$out" = "$served_ref" || exit 1'
    )
    ioctl_batch = f'out=$({ioctl} --count 500) && test "$out" = "$ioctl_ref" || exit 1'
    err, _ = cijoe.run(
        "set -e; "
        f"ioctl_ref=$({ioctl}); served_ref=$({served}); "
        f"( for batch in 1 2 3; do {served_batch}; done ) & clients=$!; "
        f"( {ioctl_batch}; while kill -0 $clients 2>/dev/null; do {ioctl_batch}; done ) & ioctls=$!; "
        "wait $clients; wait $ioctls"
    )
    assert not err, "an admin command failed or answered with another's completion"
