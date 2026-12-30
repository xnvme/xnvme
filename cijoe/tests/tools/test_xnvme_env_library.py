import re

import pytest


def grab_sysinfo(cijoe):
    info = {}

    _, state = cijoe.run("uname")
    info["os"] = state.output().lower()

    _, state = cijoe.run("cat /etc/os-release")
    info["rel"] = state.output().lower()

    return info


def test_env_library_has_spdk(cijoe):
    info = grab_sysinfo(cijoe)

    is_macos = "darwin" in info["os"]
    is_windows = "msys_nt" in info["os"]

    if not (is_macos or is_windows):
        if "alpine" in info["rel"]:
            pytest.skip("SPDK does not support Alpine Linux; skipping")
            return

        err, state = cijoe.run("xnvme env library")
        assert not err

        assert (
            "{name: 'spdk', macro: 'XNVME_BE_SPDK_ENABLED', built: yes"
            in state.output()
        )
    else:
        pytest.skip("Not Linux or FreeBSD, so skipping SPDK check")


def test_env_library_has_liburing(cijoe):
    info = grab_sysinfo(cijoe)

    if "linux" in info["os"]:
        err, state = cijoe.run("xnvme env library")
        assert not err

        assert (
            "{name: 'liburing', macro: 'XNVME_BE_LIBURING_ENABLED', built: yes"
            in state.output()
        )
    else:
        pytest.skip("Not Linux, so skipping liburing check")


def test_env_library_has_libaio(cijoe):
    info = grab_sysinfo(cijoe)

    if "linux" in info["os"]:
        err, state = cijoe.run("xnvme env library")
        assert not err

        assert (
            "{name: 'libaio', macro: 'XNVME_BE_LIBAIO_ENABLED', built: yes"
            in state.output()
        )
    else:
        pytest.skip("Not Linux, so skipping libaio check")


def test_env_library_has_libvfn(cijoe):
    info = grab_sysinfo(cijoe)

    if "linux" in info["os"]:
        err, state = cijoe.run("xnvme env library")
        assert not err

        assert (
            "{name: 'libvfn', macro: 'XNVME_BE_LIBVFN_ENABLED', built: yes"
            in state.output()
        )
    else:
        pytest.skip("Not Linux, so skipping libvfn/vfio check")


def test_env_library_has_all_combos(cijoe):
    """Verify every combo in get_backend_configurations() exists in 'xnvme env library'"""
    from ..xnvme_be_combinations import get_backend_configurations

    info = grab_sysinfo(cijoe)

    if "linux" in info["os"]:
        os_key = "linux"
    elif "freebsd" in info["os"]:
        os_key = "freebsd"
    elif "darwin" in info["os"]:
        os_key = "macos"
    elif "msys_nt" in info["os"]:
        os_key = "windows"
    else:
        pytest.skip(f"Unknown OS: {info['os']}")
        return

    err, state = cijoe.run("xnvme env library")
    assert not err

    output = state.output()

    # Optional backends that depend on compile-time flags
    optional = {
        "spdk": "XNVME_BE_SPDK_ENABLED",
        "libvfn": "XNVME_BE_LIBVFN_ENABLED",
        "io_uring": "XNVME_BE_LIBURING_ENABLED",
        "io_uring_cmd": "XNVME_BE_LIBURING_ENABLED",
        "io_uring_bdev": "XNVME_BE_LIBURING_ENABLED",
        "io_uring_file": "XNVME_BE_LIBURING_ENABLED",
        "libaio": "XNVME_BE_LIBAIO_ENABLED",
        "libaio_bdev": "XNVME_BE_LIBAIO_ENABLED",
        "libaio_file": "XNVME_BE_LIBAIO_ENABLED",
        "upcie": "XNVME_BE_UPCIE_ENABLED",
        "upcie-cuda": "XNVME_BE_UPCIE_CUDA_ENABLED",
        "upcie-hip": "XNVME_BE_UPCIE_HIP_ENABLED",
        "io_uring_dmabuf": "XNVME_BE_LIBURING_DMABUF_ENABLED",
    }

    combos = get_backend_configurations()
    missing = []
    for combo in combos.get(os_key, []):
        be_name = combo["be"][0]
        # Skip optional backends not compiled in
        if be_name in optional and f"conf: {optional[be_name]}" not in output:
            continue
        if f"name: '{be_name}'" not in output:
            missing.append(be_name)

    assert not missing, f"Backend configs missing from 'xnvme env library': {missing}"


def test_env_library_has_vcs(cijoe):
    """The version line names the revision the library was built from"""

    err, state = cijoe.run("xnvme env library")
    assert not err

    match = re.search(r"vcs: '([^']*)'", state.output())
    assert match, "no vcs field in the version line"
    assert match.group(1) not in ["", "unknown"], "build carries no revision"


def test_version_flag_matches_env_library(cijoe):
    """Every tool answers --version with the same line as 'xnvme env library'"""

    err, state = cijoe.run("xnvme env library")
    assert not err
    expected = re.search(r"ver: \{[^}]*\}", state.output()).group(0)

    for tool in [
        "xnvme",
        "xnvme homi",
        "xnvme qublk",
        "xnvme perf-storage",
        "xnvme perf-buf",
        "xnvme perf-xfer",
    ]:
        # qublk is only built where the ublk UAPI header is available
        if (
            tool == "xnvme qublk"
            and cijoe.run('test -x "$(xnvme --exec-path)/xnvme-qublk"')[0]
        ):
            continue

        err, state = cijoe.run(f"{tool} --version")
        assert not err
        assert expected in state.output()
        assert (
            "WARNING" not in state.output()
        ), "tool and library built from different revisions"


def test_systemd_units_installed(cijoe):
    """Where systemd's pkg-config file is, the build installs the homi and qublk units"""

    info = grab_sysinfo(cijoe)
    if "linux" not in info["os"]:
        pytest.skip("Not Linux, so skipping the systemd units check")
        return

    err, _ = cijoe.run("pkg-config --exists systemd")
    if err:
        pytest.skip("No systemd pkg-config file, so the build leaves the units out")
        return

    err, state = cijoe.run("pkg-config xnvme --variable=prefix")
    assert not err, "pkg-config does not find the installed xNVMe"
    prefix = state.output().strip()

    err, state = cijoe.run(
        f"pkg-config --define-variable=rootprefix={prefix} --variable=systemdsystemunitdir systemd"
    )
    assert not err
    unitdir = state.output().strip()

    for unit in ["xnvme-homi@.service", "xnvme-qublk@.service"]:
        err, _ = cijoe.run(f"test -f {unitdir}/{unit}")
        assert not err, f"{unit} is not installed in {unitdir}"
