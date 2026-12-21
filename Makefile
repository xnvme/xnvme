#
# xNVMe uses meson, however, to provide the conventional practice of:
#
# ./configure
# make
# make install
#
# The initial targets of this Makefile supports the behavior, instrumenting
# meson based on the options passed to "./configure". However, to do proper configuration then
# actually use meson, this is just here to get one started, showing some default usage of meson and
# providing pointers to where to read about meson.
#
# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

ifeq ($(PLATFORM_ID),Windows)
else
PLATFORM_ID = $$( uname -s )
endif
PLATFORM = $$( \
	case $(PLATFORM_ID) in \
		( Linux | FreeBSD | OpenBSD | NetBSD | Windows | Darwin ) echo $(PLATFORM_ID) ;; \
		( * ) echo Unrecognized ;; \
	esac)

CTAGS = $$( \
	case $(PLATFORM_ID) in \
		( Linux | Darwin ) echo "ctags" ;; \
		( FreeBSD | OpenBSD | NetBSD | Windows) echo "exctags" ;; \
		( * ) echo Unrecognized ;; \
	esac)

MAKE = $$( \
	case $(PLATFORM_ID) in \
		( Linux | Windows | Darwin ) echo "make" ;; \
		( FreeBSD | OpenBSD | NetBSD ) echo "gmake" ;; \
		( * ) echo Unrecognized ;; \
	esac)

MESON = $$( \
	case $(PLATFORM_ID) in \
		( Linux | Windows | Darwin ) echo "meson" ;; \
		( FreeBSD | OpenBSD | NetBSD ) echo "meson" ;; \
		( * ) echo Unrecognized ;; \
	esac)

NPROC = $$( \
	case $(PLATFORM_ID) in \
		( Linux | Windows ) nproc ;; \
		( FreeBSD | OpenBSD | NetBSD | Darwin ) sysctl -n hw.ncpu ;; \
		( * ) echo Unrecognized ;; \
	esac)

GIT = $$( \
	case $(PLATFORM_ID) in \
		( Linux | Windows | Darwin ) echo "git" ;; \
		( FreeBSD | OpenBSD | NetBSD ) echo "git" ;; \
		( * ) echo Unrecognized ;; \
	esac)

# This is done to avoid appleframework deprecation warnings
export MACOSX_DEPLOYMENT_TARGET=11.0

BUILD_DIR?=builddir
TOOLBOX_DIR?=toolbox
CIJOE_GUEST_FILE := cijoe/current.guest
PROJECT_VER = $$( python3 $(TOOLBOX_DIR)/xnvme_ver.py --path meson.build )

TRANSPORT ?= pcie

ALLOW_DIRTY ?= 0

define default-help
# Invoke: 'make help'
endef
.PHONY: default
default: help

define common-help
# Invokes: make info git-setup clean config build tags
#
# The common behavior when invoking 'make', that is, dump out info relevant to
# the system, generate ctags, setup git-hoooks, configure the meson-build and
# start compiling
endef
.PHONY: common
common: info tags git-setup clean config build

define config-help
# Configure Meson
endef
.PHONY: config
config:
	@echo "## xNVMe: make config"
	CC=$(CC) CXX=$(CXX) $(MESON) setup $(BUILD_DIR)
	@echo "## xNVMe: make config [DONE]"

define config-debug-help
# Configure Meson to compile xNVMe with '--buildtype=debug'
endef
.PHONY: config-debug
config-debug:
	@echo "## xNVMe: make config-debug"
	CC=$(CC) CXX=$(CXX) $(MESON) setup $(BUILD_DIR) \
		 --buildtype=debug
	@echo "## xNVMe: make config-debug [DONE]"

define config-slim-help
# Configure Meson to compile xNVMe without any third-party libraries
endef
.PHONY: config-slim
config-slim:
	@echo "## xNVMe: make config-slim"
	CC=$(CC) CXX=$(CXX) $(MESON) setup $(BUILD_DIR) \
	   -Dwith-spdk=disabled \
		 -Dwith-liburing=disabled \
		 -Dwith-libvfn=disabled \
		 -Dwith-libaio=disabled \
		 -Dwith-isal=disabled
	@echo "## xNVMe: make config-slim [DONE]"

define docs-help
# Build docs using the new tooling (ctags, doxygen, apigen, toolchain, sphinx)
endef
.PHONY: docs
docs: tags-xnvme-public
	@echo "## xNVMe: make docs"
	xnvme-docs-clean
	mkdir -p docs/builddir/doxy
	cd docs/tooling && doxygen doxy.cfg 2> ../builddir/doxy/warnings.log; rc=$$?; cat ../builddir/doxy/warnings.log; exit $$rc
	! grep 'unknown command' docs/builddir/doxy/warnings.log
	xnvme-docs-apigen --tags tags --output docs/api
	xnvme-docs-toolchain
	xnvme-docs-build-html
	@echo "## xNVMe: make docs [DONE]"

define docker-help
# Drop into a privileged docker instance with the repository bind-mounted at /tmp/xnvme
endef
.PHONY: docker
docker:
	@echo "## xNVMe: docker"
	mkdir -p /tmp/artifacts
	docker run -it --privileged -w /tmp/xnvme --mount type=bind,source="$(shell pwd)",target=/tmp/xnvme --mount type=bind,source=/tmp/artifacts,target=/tmp/artifacts $(DEVENV_IMAGE) bash
	@echo "## xNVME: docker [DONE]"

CIJOE_GUEST_CONFIGS = --config configs/fio.toml --config configs/xnvme.toml --config configs/$(GUEST).toml
GUEST_FAMILY = $(firstword $(subst -, ,$(or $(DEVENV_GUEST),$(shell cat $(CIJOE_GUEST_FILE) 2>/dev/null))))
CIJOE_PASSTHRU_FILE := cijoe/current.passthru.toml
define PASSTHRU_RIG
[rig.devices.nvme0]
host = "$(PASSTHRU)"
endef
ifneq ($(PASSTHRU),)
$(file >$(CIJOE_PASSTHRU_FILE),$(PASSTHRU_RIG))
endif
export PASSTHRU
RIG_DEFAULT = $(if $(PASSTHRU),storage-node-passthru passthru-$(GUEST_FAMILY) $(CIJOE_PASSTHRU_FILE),storage-node-emulated homi-queues)$(if $(filter windows,$(GUEST_FAMILY)), uefi-secureboot-tpm)
CIJOE_RIG_FILE := cijoe/current.rig
ifeq ($(origin RIG),undefined)
RIG = $(if $(filter guest-start verify-guest docgen-guest devenv-up,$(MAKECMDGOALS)),$(RIG_DEFAULT),$(or $(shell cat $(CIJOE_RIG_FILE) 2>/dev/null),$(RIG_DEFAULT)))
endif
export RIG
DEVENV_CIJOE ?= /opt/systems-devenv/cijoe
DEVENV_RIGS ?= /opt/systems-devenv/rigs
rig_file = $(firstword $(wildcard $(abspath $(1)) $(CURDIR)/cijoe/rigs/$(1).toml $(DEVENV_RIGS)/$(1).toml))
RIG_CONFIGS = $(foreach r,$(RIG),--config $(or $(call rig_file,$(r)),$(error no rig '$(r)'; is this the systems-devenv host container?)))

DEVENV_IMAGE ?= ghcr.io/refenv/systems-devenv/host:v0.25.1
DEVENV_ENGINE ?= docker
DEVENV_NAME ?= systems-devenv-$(notdir $(CURDIR))
DEVENV_HOME ?= $(CURDIR)/.devenv
# A directory per systems-devenv version: the guest images of two versions have the same name,
# and a newer one would replace an image that a guest of the older version runs on
DEVENV_CACHE ?= $(HOME)/.cache/systems-devenv/$(lastword $(subst :, ,$(DEVENV_IMAGE)))
# Rootless Podman drops the user's supplementary groups, among them the group of /dev/kvm,
# unless told to keep them; Docker has no such option
DEVENV_ROOTLESS ?= $(shell $(DEVENV_ENGINE) info --format '{{.Host.Security.Rootless}}' 2>/dev/null)
# A worktree's .git names the git directory of its main checkout, which the
# container then needs at the same path
DEVENV_GIT_DIR := $(shell git rev-parse --path-format=absolute --git-common-dir 2>/dev/null)
DEVENV_GUEST ?= $(shell cat $(CIJOE_GUEST_FILE) 2>/dev/null)
export DEVENV_TESTS = $(TESTS)
DEVENV_SSH_CONFIG = import sys, tomllib; c = tomllib.load(open(sys.argv[1], "rb"))["qemu"]; g = c["default_guest"]; f = c["guests"][g]["system_args"]["tcp_forward"]; print(f"[qemu.guests.{g}.system_args.tcp_forward]\nhost = {f['host']}\nguest = {f['guest']}\nhost_address = \"0.0.0.0\"")
export DEVENV_SSH_CONFIG
DEVENV_RUN = $(DEVENV_ENGINE) exec -e DEVENV_TESTS -e DEVENV_SSH_CONFIG -e RIG -e PASSTHRU $(DEVENV_NAME) bash -euo pipefail -c 'export PATH=$$HOME/.local/bin:$$PATH; $(1)'

define devenv-up-help
# Start the systems-devenv host container, unless running, the guest in it, and
# provision this tree into the guest
#
# Optional: DEVENV_GUEST=<guest> (default: cijoe/current.guest),
#           RIG=<rigs> (default: storage-node-emulated homi-queues),
#           PASSTHRU=<bdf> (a drive of this machine, on storage-node-passthru), DEVENV_HOME,
#           DEVENV_ENGINE=podman, DEVENV_IMAGE
endef
.PHONY: devenv-up
devenv-up:
	@echo "## xNVMe: devenv-up ($(DEVENV_GUEST))"
	@test -n "$(DEVENV_GUEST)" || { echo "ERR: no guest; give DEVENV_GUEST=<guest>"; false; }
	$(MAKE) devenv-host
	$(call DEVENV_RUN,make guest-env <<< "$(DEVENV_GUEST)" && \
		python3 -c "$$DEVENV_SSH_CONFIG" cijoe/configs/$(DEVENV_GUEST).toml > /root/devenv-ssh.toml && \
		flock /root/system_imaging/.lock make guest-start GUEST_CONFIGS="--config /root/devenv-ssh.toml")
	$(MAKE) devenv-provision
	@echo "## xNVMe: devenv-up [DONE]"

define devenv-host-help
# Start the systems-devenv host container, unless running, without a guest
#
# Optional: DEVENV_HOME, DEVENV_ENGINE=podman, DEVENV_IMAGE
endef
.PHONY: devenv-host
devenv-host:
	@echo "## xNVMe: devenv-host"
	mkdir -p $(DEVENV_HOME) $(DEVENV_CACHE)
	$(DEVENV_ENGINE) inspect $(DEVENV_NAME) >/dev/null 2>&1 || \
		$(DEVENV_ENGINE) run -d --name $(DEVENV_NAME) --privileged \
			$(if $(filter true,$(DEVENV_ROOTLESS)),--group-add keep-groups) \
			--ulimit memlock=-1 -p 127.0.0.1::4200 \
			-v $(CURDIR):/tmp/xnvme -v $(DEVENV_HOME):/root \
			-v $(DEVENV_CACHE):/root/system_imaging -w /tmp/xnvme \
			$(if $(filter-out $(CURDIR)/.git,$(DEVENV_GIT_DIR)),-v $(DEVENV_GIT_DIR):$(DEVENV_GIT_DIR)) \
			$(DEVENV_IMAGE) sleep infinity
	@echo "## xNVMe: devenv-host [DONE]"

define devenv-run-help
# Run CMD in the host container, starting it unless running; no guest is
# booted, so this is for what the CI runs in the container itself, such as
# 'make common install gen-man-pages'
#
# Required: CMD=<command>; quote with double quotes inside it, and write a
#           shell '$' as '$$', as make expands it first
endef
.PHONY: devenv-run
devenv-run:
	$(if $(strip $(CMD)),,$(error no command; give CMD=<command>))
	$(MAKE) devenv-host
	@echo "## xNVMe: devenv-run"
	$(call DEVENV_RUN,$(CMD))
	@echo "## xNVMe: devenv-run [DONE]"

define devenv-provision-help
# Build this tree's source archive and provision it into the running guest
# from scratch: dependencies, a clean build, the Python bindings and fio
endef
.PHONY: devenv-provision
devenv-provision:
	@echo "## xNVMe: devenv-provision"
	$(call DEVENV_RUN,make gen-artifacts ALLOW_DIRTY=1 && make guest-provision)
	@echo "## xNVMe: devenv-provision [DONE]"

define devenv-sync-help
# Update the provisioned guest's source with this tree and rebuild only what
# changed; devenv-provision starts over
endef
.PHONY: devenv-sync
devenv-sync:
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: devenv-sync ($(GUEST))"
	$(call DEVENV_RUN,cd cijoe && cijoe tasks/devenv-sync.yaml --monitor \
		$(CIJOE_GUEST_CONFIGS) \
		--output cijoe-output-devenv-sync)
	@echo "## xNVMe: devenv-sync [DONE]"

define devenv-test-help
# Run tests in the running guest: those TESTS selects, or the guest's test task
#
# Optional: TESTS=<pytest args>, e.g. TESTS='-k test_verify tests/logic'; without
#           it TRANSPORT=<transport> and TEST_STEPS=<steps>, as for guest-test
endef
.PHONY: devenv-test
devenv-test:
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: devenv-test ($(GUEST))"
ifneq ($(TESTS),)
	$(call DEVENV_RUN,cd cijoe && cijoe tasks/devenv-tests.yaml --monitor \
		$(CIJOE_GUEST_CONFIGS) \
		--output cijoe-output-devenv-tests)
else
	$(call DEVENV_RUN,make guest-test TRANSPORT=$(TRANSPORT) TEST_STEPS="$(TEST_STEPS)")
endif
	@echo "## xNVMe: devenv-test [DONE]"

define devenv-docgen-help
# Generate the documentation in the running guest, from the source it has;
# run devenv-sync first for this tree's
endef
.PHONY: devenv-docgen
devenv-docgen:
	@echo "## xNVMe: devenv-docgen"
	$(call DEVENV_RUN,make docgen-deps guest-docgen)
	@echo "## xNVMe: devenv-docgen [DONE]"

define devenv-shell-help
# Open a shell in the host container
endef
.PHONY: devenv-shell
devenv-shell:
	$(DEVENV_ENGINE) exec -it $(DEVENV_NAME) bash

define devenv-ssh-help
# SSH into the guest as root, on the port the host container publishes it on
endef
.PHONY: devenv-ssh
devenv-ssh:
	ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
		-p $$($(DEVENV_ENGINE) port $(DEVENV_NAME) 4200 | head -1 | sed 's/.*://') root@localhost

define devenv-down-help
# Stop the guest and remove the host container; DEVENV_HOME is kept
endef
.PHONY: devenv-down
devenv-down:
	@echo "## xNVMe: devenv-down"
	-$(call DEVENV_RUN,make guest-stop)
	$(DEVENV_ENGINE) rm -f $(DEVENV_NAME)
	@echo "## xNVMe: devenv-down [DONE]"

define cijoe-install-help
# Install CIJOE and dependencies via pipx (used by CI and guest-env)
endef
.PHONY: cijoe-install
cijoe-install:
	@echo "## xNVMe: cijoe-install"
	pipx install cijoe/ --include-deps --force
	if [ -d $(DEVENV_CIJOE) ]; then pipx inject xnvme-cijoe $(DEVENV_CIJOE) --force; fi
	@echo "## xNVMe: cijoe-install [DONE]"

define guest-env-help
# Setup guest environment: install CIJOE, check QEMU, select guest
endef
.PHONY: guest-env
guest-env: cijoe-install
	@echo "## xNVMe: guest-env"
	@python3 $(TOOLBOX_DIR)/dev_setup_check.py
	@python3 $(TOOLBOX_DIR)/guest_select.py cijoe/
	@echo "## xNVMe: guest-env [DONE]"

define guest-select-help
# Interactive menu to select the active QEMU guest (or pipe: echo debian-trixie | make guest-select)
endef
.PHONY: guest-select
guest-select:
	@python3 $(TOOLBOX_DIR)/guest_select.py cijoe/

define guest-start-help
# Kill, initialize, and start the QEMU guest (reads from cijoe/current.guest)
#
# Optional: GUEST_CONFIGS='--config <file> ...', layered over the guest's own
endef
.PHONY: guest-start
guest-start:
	@if [ ! -f "$(CIJOE_GUEST_FILE)" ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: No guest selected                        "; \
		echo "                                               "; \
		echo " Run: make guest-select                        "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: guest-start ($(GUEST), rig=$(RIG))"
	echo "$(RIG)" > $(CIJOE_RIG_FILE)
	cd cijoe && cijoe "tasks/guest.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		--config "configs/system_imaging.toml" \
		$(RIG_CONFIGS) \
		$(GUEST_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-guest-start,cijoe-output-guest-start)" \
		guest_kill \
		stage_nosi_guest \
		guest_initialize \
		guest_start \
		root_unlock \
		guest_check
	@echo "## xNVMe: guest-start [DONE]"

PROVISION_STEPS = xnvme_source_sync xnvme_build_prep test_deps test_tools xnvme_build xnvme_install ldconfig stabilize_nvme_naming xnvme_bindings_py_install_tgz fio_prep
PROVISION_STEPS_WINDOWS = xnvme_source_sync xnvme_build_prep xnvme_build xnvme_install

define guest-provision-help
# Sync source, build, and install xNVMe inside the guest (reads from cijoe/current.guest)
#
# Requires: /tmp/artifacts/xnvme-src.tar.gz (run: make gen-artifacts ALLOW_DIRTY=1)
endef
.PHONY: guest-provision
guest-provision:
	@if [ ! -f "$(CIJOE_GUEST_FILE)" ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: No guest selected                        "; \
		echo "                                               "; \
		echo " Run: make guest-select                        "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@if [ ! -f /tmp/artifacts/xnvme-src.tar.gz ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: /tmp/artifacts/xnvme-src.tar.gz missing  "; \
		echo "                                               "; \
		echo " Run: make gen-artifacts ALLOW_DIRTY=1         "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	@echo "## xNVMe: guest-provision ($(GUEST))"
	cd cijoe && cijoe "tasks/provision-using-tgz.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-guest-provision,cijoe-output-guest-provision)" \
		-l \
		$(if $(filter windows,$(GUEST_FAMILY)),$(PROVISION_STEPS_WINDOWS),$(PROVISION_STEPS))
	@echo "## xNVMe: guest-provision [DONE]"

define guest-test-help
# Run the CIJOE test task for the selected guest (reads from cijoe/current.guest)
#
# Optional: CIJOE_OUTPUT=<prefix> for CI artifact naming
endef
.PHONY: guest-test
guest-test:
	@if [ ! -f "$(CIJOE_GUEST_FILE)" ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: No guest selected                        "; \
		echo "                                               "; \
		echo " Run: make guest-select                        "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: guest-test ($(GUEST), transport=$(TRANSPORT))"
	cd cijoe && cijoe "tasks/test-$(GUEST)-$(TRANSPORT).yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-test-results,cijoe-output-guest-test)" \
		$(TEST_STEPS)
	@echo "## xNVMe: guest-test [DONE]"

define guest-stop-help
# Stop (kill) the QEMU guest (reads from cijoe/current.guest)
endef
.PHONY: guest-stop
guest-stop:
	@if [ ! -f "$(CIJOE_GUEST_FILE)" ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: No guest selected                        "; \
		echo "                                               "; \
		echo " Run: make guest-select                        "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: guest-stop ($(GUEST))"
	cd cijoe && cijoe "tasks/guest.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		--config "configs/system_imaging.toml" \
		$(RIG_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-guest-stop,cijoe-output-guest-stop)" \
		guest_kill
	@echo "## xNVMe: guest-stop [DONE]"

define git-setup-help
# Do git config for: 'core.hooksPath' and 'blame.ignoreRevsFile'
endef
.PHONY: git-setup
git-setup:
	@echo "## xNVMe: git-setup"
	./$(TOOLBOX_DIR)/pre-commit-check.sh;
	$(GIT) config blame.ignoreRevsFile .git-blame-ignore-revs || true
	@echo "## xNVMe: git-setup [DONE]"

define format-help
# Run code format (style, code-conventions and language-integrity) on staged changes
endef
.PHONY: format
format:
	@echo "## xNVMe: format"
	pre-commit run
	@echo "## xNVME: format [DONE]"

define format-all-help
# Run code format (style, code-conventions and language-integrity) on staged and committed changes
endef
.PHONY: format-all
format-all:
	@echo "## xNVMe: format-all"
	pre-commit run --all-files
	@echo "## xNVME: format-all [DONE]"

define info-help
# Print information relevant to xNVMe
#
# Such as:
# - OS
# - Project version
# - Versions of tools
endef
.PHONY: info
info:
	@echo "## xNVMe: make info"
	@echo "PLATFORM: $(PLATFORM)"
	@echo "CC: $(CC)"
	@echo "CXX: $(CXX)"
	@echo "MAKE: $(MAKE)"
	@echo "CTAGS: $(CTAGS)"
	@echo "NPROC: $(NPROC)"
	@echo "PROJECT_VER: $(PROJECT_VER)"
	@echo "## xNVMe: make info [DONE]"

define build-help
# Build xNVMe with Meson
endef
.PHONY: build
build: info _require_builddir
	@echo "## xNVMe: make build"
	$(MESON) compile -C $(BUILD_DIR)
	@echo "## xNVMe: make build [DONE]"

define verify-ramdisk-help
# Build, install, prepare fio, and run the CIJOE ramdisk test suite
endef
.PHONY: verify-ramdisk
verify-ramdisk:
	@if [ "$$(id -u)" -ne 0 ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: 'make verify-ramdisk' requires root      "; \
		echo "                                               "; \
		echo " This target assumes a CI environment running  "; \
		echo " as root. Run it in CI or as root locally.     "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	@echo "## xNVMe: make verify-ramdisk"
	@if [ ! -d "$(BUILD_DIR)" ]; then \
		CC=$(CC) CXX=$(CXX) $(MESON) setup $(BUILD_DIR); \
	fi
	$(MESON) compile -C $(BUILD_DIR)
	$(MESON) install -C $(BUILD_DIR)
	ldconfig || true
	cd cijoe && cijoe fio_prep \
		--monitor \
		--config "configs/ramdisk-linux.toml" \
		--config "configs/fio.toml" \
		--config "configs/xnvme.toml" \
		$(if $(CIJOE_OUTPUT),--output "$(CIJOE_OUTPUT)-prep-fio")
	cd cijoe && cijoe "tasks/test-ramdisk.yaml" \
		--monitor \
		--config "configs/ramdisk-linux.toml" \
		--config "configs/fio.toml" \
		--config "configs/xnvme.toml" \
		$(if $(CIJOE_OUTPUT),--output "$(CIJOE_OUTPUT)-test-ramdisk")
	@echo "## xNVMe: make verify-ramdisk [DONE]"

define verify-guest-help
# Chain: guest-start + guest-provision + guest-test (reads from cijoe/current.guest)
#
# Requires: the systems-devenv host container (run: make devenv-up, or make docker)
# Requires: Guest selected via 'make guest-select'
# Requires: /tmp/artifacts/xnvme-src.tar.gz (run: make gen-artifacts ALLOW_DIRTY=1)
# Optional: CIJOE_OUTPUT=<prefix> for CI artifact naming
endef
.PHONY: verify-guest
verify-guest:
	@if [ ! -f /tmp/artifacts/xnvme-src.tar.gz ]; then \
		echo ""; \
		echo "+=============================================+"; \
		echo "                                               "; \
		echo " ERR: /tmp/artifacts/xnvme-src.tar.gz missing  "; \
		echo "                                               "; \
		echo " Run: make gen-artifacts ALLOW_DIRTY=1         "; \
		echo "                                               "; \
		echo "+=============================================+"; \
		echo ""; \
		false; \
	fi
	$(MAKE) guest-start guest-provision guest-test

define guest-bench-help
# Prepare the provisioned guest for benchmarking, then run a benchmark in it
# (reads from cijoe/current.guest)
#
# Optional: BENCH=latency (default) or bdev, CIJOE_OUTPUT=<prefix>
endef
BENCH ?= latency
BENCH_CONFIGS = --config configs/xnvme.toml --config configs/$(GUEST).toml --config configs/bench-$(GUEST_FAMILY).toml
BENCH_PREP_STEPS_WINDOWS = fio_prep
BENCH_TASKS_latency = benchmark-latency
BENCH_TASKS_bdev = benchmark-provisioning-linux bench
.PHONY: guest-bench
guest-bench:
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: guest-bench ($(GUEST), bench=$(BENCH))"
	cd cijoe && cijoe "tasks/benchmark-provisioning.yaml" \
		--monitor \
		$(BENCH_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-bench-prep,cijoe-output-bench-prep)" \
		$(if $(filter windows,$(GUEST_FAMILY)),$(BENCH_PREP_STEPS_WINDOWS))
	rm -rf cijoe/bench-results cijoe/latency-*-benchmark
	$(foreach w,$(or $(BENCH_TASKS_$(BENCH)),$(error BENCH must be latency or bdev)),(cd cijoe && cijoe "tasks/$(w).yaml" \
		--monitor \
		$(BENCH_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-$(w),cijoe-output-$(w))") &&) true
	@echo "## xNVMe: guest-bench [DONE]"

define docgen-deps-help
# Install xNVMe's documentation tooling where cijoe runs; doxygen, graphviz and
# ctags come with the systems-devenv host container
endef
.PHONY: docgen-deps
docgen-deps:
	@echo "## xNVMe: docgen-deps"
	pipx install --force ./docs/tooling
	@echo "## xNVMe: docgen-deps [DONE]"

define guest-docgen-help
# Generate the documentation in the provisioned guest, the transport
# tutorials' reports first (reads from cijoe/current.guest)
#
# Requires: docgen-deps
# Optional: CIJOE_OUTPUT=<prefix> for CI artifact naming
endef
.PHONY: guest-docgen
guest-docgen:
	$(eval GUEST := $(shell cat $(CIJOE_GUEST_FILE)))
	@echo "## xNVMe: guest-docgen ($(GUEST))"
	cd cijoe && cijoe "tasks/transports-tcp-spdk.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "cijoe-output-transports-spdk"
	cd cijoe && cijoe "tasks/transports-tcp-linux.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "cijoe-output-transports-linux"
	cd cijoe && cijoe "tasks/docgen.yaml" \
		--monitor \
		$(CIJOE_GUEST_CONFIGS) \
		$(RIG_CONFIGS) \
		--output "$(if $(CIJOE_OUTPUT),$(CIJOE_OUTPUT)-docs,cijoe-output-docgen)"
	@echo "## xNVMe: guest-docgen [DONE]"

define docgen-guest-help
# Start and provision a QEMU guest, then generate the documentation in it
# (reads from cijoe/current.guest)
#
# Requires: the systems-devenv host container, docgen-deps
# Requires: Guest selected via 'make guest-select'
# Requires: /tmp/artifacts/xnvme-src.tar.gz (run: make gen-artifacts ALLOW_DIRTY=1)
# Optional: CIJOE_OUTPUT=<prefix> for CI artifact naming
endef
.PHONY: docgen-guest
docgen-guest: guest-start guest-provision
	$(MAKE) guest-docgen
	@echo "## xNVMe: docgen-guest [DONE]"

define install-help
# Install xNVMe with Meson
endef
.PHONY: install
install: _require_builddir
	@echo "## xNVMe: make install"
	$(MESON) install -C $(BUILD_DIR)
	@echo "## xNVMe: make install [DONE]"

define test-help
# Test xNVMe with Meson
endef
.PHONY: test
test: _require_builddir
	@echo "## xNVMe: make test"
	$(MESON) test -C $(BUILD_DIR)
	@echo "## xNVMe: make test [DONE]"

define uninstall-help
# Uninstall xNVMe with Meson
endef
.PHONY: uninstall
uninstall:
	@echo "## xNVMe: make uninstall"
	@if [ ! -d "$(BUILD_DIR)" ]; then		\
		echo "Missing builddir('$(BUILD_DIR))";	\
		false;					\
	fi
	cd $(BUILD_DIR) && $(MESON) --internal uninstall
	@echo "## xNVMe: make uninstall [DONE]"

define deb-dev-help
# Build a binary DEB of the checkout's build, for a test box
#
# NOTE: The binary DEB packages generated here are not meant to be used for anything
# but easy install/uninstall during test and development
endef
.PHONY: deb-dev
deb-dev: _require_builddir
	@echo "## xNVMe: make deb-dev"
	rm -rf $(BUILD_DIR)/meson-dist/deb
	python3 $(TOOLBOX_DIR)/meson_dist_deb_build.py \
		--deb-description "xNVMe binary package for test/development" \
		--deb-maintainer "See GitHUB and https://xnvme.io/" \
		--builddir $(BUILD_DIR) \
		--workdir $(BUILD_DIR)/meson-dist/deb \
		--output $(BUILD_DIR)/meson-dist/xnvme.deb
	@echo "## xNVMe: make deb-dev [DONE]; find it here:"
	find $(BUILD_DIR)/meson-dist/ -name '*.deb'

define deb-dist-help
# Build the Debian packages from the source archive without subprojects, with
# the packaging at DEB_PKG, a checkout of salsa.debian.org/safl/xnvme; SRC_TGZ
# names the archive, by default what 'make gen-src-archive' made
endef
.PHONY: deb-dist
deb-dist:
	@echo "## xNVMe: make deb-dist"
	@ver=$(PROJECT_VER); \
	src=$${SRC_TGZ:-$(BUILD_DIR)/meson-dist/xnvme-$$ver.tar.gz}; \
	top=$(abspath $(BUILD_DIR))/debbuild; \
	test -d "$(DEB_PKG)/debian" || { echo "DEB_PKG must name a checkout of the packaging"; exit 1; }; \
	rm -rf $$top && mkdir -p $$top/xnvme-$$ver && \
	cp "$$src" "$$top/xnvme_$$ver.orig.tar.gz" && \
	tar xzf "$$src" -C $$top/xnvme-$$ver --strip-components=1 && \
	cp -r "$(DEB_PKG)/debian" $$top/xnvme-$$ver/debian && \
	cd $$top/xnvme-$$ver && \
	if ! head -1 debian/changelog | grep -q "($$ver-"; then \
		{ printf "xnvme ($$ver-1) unstable; urgency=medium\n\n  * Built by 'make deb-dist' from the source archive\n\n -- %s  %s\n\n" \
			"$$(sed -n 's/^Maintainer: //p' debian/control)" "$$(date -R)"; cat debian/changelog; } > debian/changelog.new && \
		mv debian/changelog.new debian/changelog; \
	fi && \
	dpkg-buildpackage -us -uc -b
	@echo "## xNVMe: make deb-dist [DONE]; find it here:"
	find $(BUILD_DIR)/debbuild/ -maxdepth 1 -name '*.deb'

define install-deb-help
# Install the binary DEB package created with: make deb-dev
#
# This will install it instead of copying it directly
# into the system paths. This is convenient as it is easier to purge it by
# running eg.
#   make uninstall-deb
endef
.PHONY: install-deb
install-deb: _require_builddir
	@echo "## xNVMe: make install-deb"
	dpkg -i $(BUILD_DIR)/meson-dist/xnvme.deb
	@echo "## xNVMe: make install-deb [DONE]"

define uninstall-deb-help
# Uninstall xNVMe with apt-get
endef
.PHONY: uninstall-deb
uninstall-deb:
	@echo "## xNVMe: make uninstall-deb"
	apt-get --yes remove xnvme* || true
	@echo "## xNVMe: make uninstall-deb [DONE]"

define rpm-dev-help
# Build a binary RPM of the checkout, installing to /usr/local, for a test box
endef
.PHONY: rpm-dev
rpm-dev: _require_builddir
	@echo "## xNVMe: make rpm-dev"
	meson ${BUILD_DIR}
	git archive --format=tar HEAD > xnvme.tar
	tar rf xnvme.tar ${BUILD_DIR}/xnvme.spec
	gzip -f -9 xnvme.tar
	rpmbuild -ta xnvme.tar.gz -v --define "_topdir $(shell pwd)/${BUILD_DIR}/meson-dist" --define "_prefix /usr/local"
	@echo "## xNVMe: make rpm-dev [DONE]; find it here:"
	find $(BUILD_DIR)/meson-dist/ -name '*.rpm'

define rpm-dist-help
# Build RPMs the way a distribution would, from the source archive without
# subprojects; SRC_TGZ names it, by default what 'make gen-src-archive' made
endef
.PHONY: rpm-dist
rpm-dist:
	@echo "## xNVMe: make rpm-dist"
	@ver=$(PROJECT_VER); \
	src=$${SRC_TGZ:-$(BUILD_DIR)/meson-dist/xnvme-$$ver.tar.gz}; \
	top=$(abspath $(BUILD_DIR))/rpmbuild; \
	mkdir -p $$top/SOURCES $$top/SPECS && \
	cp "$$src" "$$top/SOURCES/xnvme-$$ver.tar.gz" && \
	sed "s/@VERSION@/$$ver/" $(TOOLBOX_DIR)/xnvme-dist.spec.in > $$top/SPECS/xnvme.spec && \
	rpmbuild -ba $$top/SPECS/xnvme.spec --define "_topdir $$top"
	@echo "## xNVMe: make rpm-dist [DONE]; find it here:"
	find $(BUILD_DIR)/rpmbuild/ -name '*.rpm'

define install-rpm-help
# Install the binary RPM package created with: make rpm-dev
# This will install it instead of copying it directly
# into the system paths. This is convenient as it is easier to purge it by
# running eg.
#   make uninstall-rpm
endef
.PHONY: install-rpm
install-rpm: _require_builddir
	@echo "## xNVMe: make install-rpm"
	rpm -ivh $(shell find $(BUILD_DIR)/meson-dist/ -name '*.rpm')
	@echo "## xNVMe: make install-rpm [DONE]"

define uninstall-rpm-help
# Uninstall xNVMe with yum
endef
.PHONY: uninstall-rpm
uninstall-rpm:
	@echo "## xNVMe: make uninstall-rpm"
	yum remove -y xnvme* || true
	@echo "## xNVMe: make uninstall-rpm [DONE]"

define clean-help
# Remove Meson builddir
endef
.PHONY: clean
clean:
	@echo "## xNVMe: make clean"
	rm -fr $(BUILD_DIR) || true
	@echo "## xNVMe: make clean [DONE]"

define clean-subprojects-help
# Remove Meson builddir as well as running 'make clean' in all subprojects
endef
.PHONY: clean-subprojects
clean-subprojects:
	@echo "## xNVMe: make clean-subprojects"
	if [ -d "subprojects/spdk" ] && [ ${PLATFORM_ID} != 'Darwin' ]; then cd subprojects/spdk &&$(MAKE) clean; fi;
	rm -fr $(BUILD_DIR) || true
	@echo "## xNVMe: make clean-subprojects [DONE]"

define gen-libconf-help
# Helper-target generating third-party/subproject/os/library-configuration string
endef
.PHONY: gen-libconf
gen-libconf:
	@echo "## xNVMe: make gen-libconf"
	./$(TOOLBOX_DIR)/xnvme_libconf.py --repos .
	@echo "## xNVMe: make gen-libconf [DONE]"

define gen-src-archive-help
# Produce a source-archive (.tar.gz) without the source of SPDK, carrying only
# the header-only uPCIe every Linux build needs, and the header-only uFuse the
# CUSE devices need
endef
.PHONY: gen-src-archive
gen-src-archive:
	@echo "## xNVMe: make gen-src-archive"
	$(MESON) setup $(BUILD_DIR) -Dbuild_subprojects=false -Dwith-spdk=disabled -Dwith-liburing=disabled -Dwith-libvfn=disabled
	if [ $(ALLOW_DIRTY) -eq 1 ]; then \
		$(MESON) dist -C $(BUILD_DIR) --no-tests --formats gztar --include-subprojects --allow-dirty; \
	else \
		$(MESON) dist -C $(BUILD_DIR) --no-tests --formats gztar --include-subprojects; \
	fi
	@echo "## xNVMe: make gen-src-archive [DONE]"

define gen-src-archive-with-subprojects-help
# Produce a source-archive (.tar.gz) with subproject-source
endef
.PHONY: gen-src-archive-with-subprojects
gen-src-archive-with-subprojects:
	@echo "## xNVMe: make gen-src-archive-with-subprojects"
	$(MESON) setup $(BUILD_DIR) -Dbuild_subprojects=false -Dwith-liburing=disabled -Dwith-libvfn=disabled
	if [ $(ALLOW_DIRTY) -eq 1 ]; then \
		$(MESON) dist -C $(BUILD_DIR) --no-tests --formats gztar --include-subprojects --allow-dirty; \
	else \
		$(MESON) dist -C $(BUILD_DIR) --no-tests --formats gztar --include-subprojects; \
	fi
	@echo "## xNVMe: make gen-src-archive-with-subprojects [DONE]"

define gen-artifacts-help
# Generate artifacts in "/tmp/artifacts" for local guest provisioning
#
# Optional: ALLOW_DIRTY=1 to allow uncommitted changes
endef
.PHONY: gen-artifacts
gen-artifacts: gen-src-archive-with-subprojects
	@echo "## xNVMe: make gen-artifacts"
	cd python/bindings && make clean build
	mkdir -p /tmp/artifacts
	cp builddir/meson-dist/xnvme-$(PROJECT_VER).tar.gz /tmp/artifacts/xnvme-src.tar.gz
	cp python/bindings/dist/xnvme-$(PROJECT_VER).tar.gz /tmp/artifacts/xnvme-py-sdist.tar.gz
	ls -l /tmp/artifacts
	@echo "## xNVMe: make gen-artifacts [DONE]"

define version-help
# Set the version in every file that carries it: make version VERSION=x.y.z
endef
.PHONY: version
version:
	@echo "## xNVMe: make version"
	@test -n "$(VERSION)" || { echo "VERSION=x.y.z is required"; exit 1; }
	python3 ./$(TOOLBOX_DIR)/xnvme_release.py --bump $(VERSION)
	@echo "## xNVMe: make version [DONE]"

define contributors-help
# Print the authors since the previous tag that CONTRIBUTORS.md does not name
endef
.PHONY: contributors
contributors:
	@python3 ./$(TOOLBOX_DIR)/xnvme_release.py --contributors

define publish-help
# Upload the release VERSION to PyPI and crates.io from the assets of its GitHub
# release: make publish VERSION=x.y.z
#
# NOTE: This target requires gh, twine and cargo, logged in to GitHub, PyPI and
# crates.io
endef
.PHONY: publish
publish:
	@echo "## xNVMe: make publish"
	@test -n "$(VERSION)" || { echo "VERSION=x.y.z is required"; exit 1; }
	python3 ./$(TOOLBOX_DIR)/xnvme_publish.py pypi $(VERSION)
	python3 ./$(TOOLBOX_DIR)/xnvme_publish.py crate $(VERSION)
	@echo "## xNVMe: make publish [DONE]"

define gen-man-pages-help
# Helper-target to produce man pages for tools (tools, examples, tests)
#
# NOTE: This target requires the binaries built in '$(BUILD_DIR)', and 'txt2man'
endef
.PHONY: gen-man-pages
gen-man-pages:
	@echo "## xNVMe: make gen-man-pages"
	python3 ./$(TOOLBOX_DIR)/xnvmec_generator.py man --output man/
	@echo "## xNVMe: make gen-man-pages [DONE]"

define tags-help
# Helper-target to produce tags and compile-commands
endef
.PHONY: tags
tags:
	@echo "## xNVMe: make tags"
	if [ -d "$(BUILD_DIR)" ]; then cp $(BUILD_DIR)/compile_commands.json .; fi;
	$(CTAGS) * --languages=C -h=".c.h" -R --exclude=$(BUILD_DIR) \
		include \
		lib \
		tools \
		examples \
		tests \
		subprojects/* \
		|| true
	@echo "## xNVMe: make tags [DONE]"

define tags-xnvme-public-help
# Make tags for public APIs
endef
.PHONY: tags-xnvme-public
tags-xnvme-public:
	@echo "## xNVMe: make tags-xnvme-public"
	$(CTAGS) --c-kinds=dfpgsu -R include/lib*.h || true
	@echo "## xNVMe: make tags-xnvme-public [DONE]"

define _require_builddir-help
# This helper is not intended to be invoked via the command-line-interface.
endef
.PHONY: _require_builddir
_require_builddir:
	@if [ ! -d "$(BUILD_DIR)" ]; then				\
		echo "";						\
		echo "+========================================+";	\
		echo "                                          ";	\
		echo " ERR: missing builddir: '$(BUILD_DIR)'    ";	\
		echo "                                          ";	\
		echo " Configure it first by running:           ";	\
		echo "                                          ";	\
		echo " 'meson setup $(BUILD_DIR)'               ";	\
		echo "                                          ";	\
		echo "+========================================+";	\
		echo "";						\
		false;							\
	fi

define clobber-help
# Invoke 'make clean' and: remove subproject builds, git-clean and git-checkout .
#
# This is intended as a way to clearing out the repository for any old "build-debris",
# take care that you have stashed/commit any of your local changes as anything unstaged
# will be removed.
endef
.PHONY: clobber
clobber: clean
	@echo "## xNVMe: clobber"
	git clean -dfx
	git clean -dfX
	git checkout .
	rm -rf subprojects/libvfn || true
	rm -rf subprojects/spdk || true
	@echo "## xNVMe: clobber [DONE]"


define help-help
# Print the description of every target
endef
.PHONY: help
help:
	@./$(TOOLBOX_DIR)/print_help.py --repos .

define help-verbose-help
# Print the verbose description of every target
endef
.PHONY: help-verbose
help-verbose:
	@./$(TOOLBOX_DIR)/print_help.py --verbose --repos .
