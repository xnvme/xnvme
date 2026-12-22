"""
The devenv-* make targets: work that needs no guest runs in the host container
without one, and devenv-up still boots one
"""

import subprocess
from pathlib import Path

ROOT = Path(__file__).parents[2]


def make(*args, dry_run=True, engine="false"):
    return subprocess.run(
        ["make", "-C", str(ROOT), "--no-print-directory"]
        + (["-n"] if dry_run else [])
        + [f"DEVENV_ENGINE={engine}", "DEVENV_NAME=devenv-test", *args],
        capture_output=True,
        text=True,
    )


def test_devenv_run_runs_the_command_in_the_container_without_a_guest():
    proc = make("devenv-run", 'CMD=echo "a b" && make gen-man-pages')
    assert proc.returncode == 0, proc.stderr
    assert "false run -d --name devenv-test" in proc.stdout
    assert "false exec" in proc.stdout and "make gen-man-pages'" in proc.stdout
    assert "guest-" not in proc.stdout


def test_devenv_run_refuses_without_a_command():
    proc = make("devenv-run", dry_run=False)
    assert proc.returncode != 0
    assert "give CMD=<command>" in proc.stderr


def test_devenv_up_still_boots_a_guest_in_the_container():
    proc = make("devenv-up", "DEVENV_GUEST=debian-trixie-iommu_disabled")
    assert proc.returncode == 0, proc.stderr
    assert "false run -d --name devenv-test" in proc.stdout
    assert "make guest-start" in proc.stdout


def test_devenv_run_mounts_the_git_directory_of_a_worktree():
    proc = make("devenv-run", "CMD=true", "DEVENV_GIT_DIR=/elsewhere/.git")
    assert proc.returncode == 0, proc.stderr
    assert "-v /elsewhere/.git:/elsewhere/.git" in proc.stdout


def test_devenv_run_mounts_no_git_directory_of_a_checkout():
    proc = make("devenv-run", "CMD=true", f"DEVENV_GIT_DIR={ROOT}/.git")
    assert proc.returncode == 0, proc.stderr
    assert f"{ROOT}/.git:" not in proc.stdout


def test_devenv_host_keeps_the_groups_of_the_user_on_rootless_podman(tmp_path):
    """Without the group of /dev/kvm, QEMU in the container cannot use KVM"""

    engine = tmp_path / "engine"
    engine.write_text('#!/bin/sh\n[ "$1" = info ] && echo true\n')
    engine.chmod(0o755)

    proc = make("devenv-host", engine=str(engine))
    assert proc.returncode == 0, proc.stderr
    assert "--group-add keep-groups" in proc.stdout


def test_devenv_host_keeps_no_groups_where_the_engine_is_not_rootless_podman():
    proc = make("devenv-host")
    assert proc.returncode == 0, proc.stderr
    assert "run -d --name devenv-test" in proc.stdout
    assert "--group-add" not in proc.stdout


def test_devenv_host_stages_the_guest_images_of_each_version_apart():
    """The guest images of two versions have the same name"""

    proc = make("devenv-host", "DEVENV_IMAGE=ghcr.io/refenv/systems-devenv/host:v9.9.9")
    assert proc.returncode == 0, proc.stderr
    assert "/.cache/systems-devenv/v9.9.9:/root/system_imaging" in proc.stdout
