# Single entry point for building, running, and testing the Wii U static recompiler and host runtime.
# Automatically enters the recomp Nix dev shell via scripts/shell.sh when needed.
REPO := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SHELL_WRAP := $(REPO)/scripts/shell.sh
# A component built with system tools needs only its own dependencies.
COMPONENT_SHELL := $(if $(shell command -v nix),$(SHELL_WRAP))
OUT ?= $(REPO)/build/recomp
HOST := $(OUT)/host
# GNU Make adds -jN to MAKEFLAGS after reading the makefile.
parallelism = $(patsubst -j%,%,$(filter -j%,$(MAKEFLAGS)))
JOBS ?= $(or $(parallelism),$(shell nproc))
requested_jobs = $(if $(filter file,$(origin JOBS)),$(parallelism),$(JOBS))

.PHONY: all host runtime services recompiler system run package bench-micro test test-ui test-core shell clean-intermediates help

all: host

help:
	@printf '%s\n' \
	  'Targets (run as `make <target>`):' \
	  '  host                 Build rpxrecomp and the graphical host $(HOST)/cafe' \
	  '  runtime              Build the SDL runtime $(HOST)/rpx-runtime without Qt' \
	  '  services             Build the console management CLI without the desktop frontend' \
	  '  recompiler           Build only the Rust rpxrecomp binary' \
	  '  system               Build host, IOSU, root, and system titles into $(OUT)' \
	  '                       (uses local dumps; pass SETUP_ARGS="--keep-build" or "--title menu")' \
	  '  run                  Build host if needed and run $(HOST)/cafe (pass ARGS=...)' \
	  '  package              Build build/appimage/Cafe-x86_64.AppImage with Podman or Docker' \
	  '  bench-micro          Run the micro-benchmarks (pass BENCH_ARGS="--json OUT" or "--compare BASELINE.json")' \
	  '  test-core            Run CI checks with local tools (no Nix, GPU or dump needed)' \
	  '  test-ui              Run focused Qt UI and storage tests in the dev shell' \
	  '  test                 Run the Rust + C++ + Vulkan unit test suite' \
	  '  shell                Open an interactive recomp dev shell' \
	  '  clean-intermediates  Remove intermediate C/object files from $(OUT) bundles'

recompiler:
	@$(COMPONENT_SHELL) cargo build --release --manifest-path $(REPO)/Cargo.toml

host: recompiler
	@$(SHELL_WRAP) $(MAKE) -f $(REPO)/runtime/host.mk HOST=$(HOST) -j$(JOBS)

# The two submakes write the same objects when both frontends are requested together.
ifneq ($(filter all host run,$(MAKECMDGOALS)),)
runtime services: host
else
services: recompiler
	@$(COMPONENT_SHELL) cmake -S $(REPO)/platform -B $(HOST)/services -G Ninja -DCMAKE_BUILD_TYPE=Release
	@$(COMPONENT_SHELL) cmake --build $(HOST)/services --parallel $(JOBS)
endif
runtime:
	@$(COMPONENT_SHELL) $(MAKE) -f $(REPO)/runtime/host.mk HOST=$(HOST) -j$(JOBS) runtime

system:
	@$(REPO)/scripts/setup.sh --out $(OUT) $(SETUP_ARGS)

run: host
	@$(SHELL_WRAP) $(HOST)/cafe $(ARGS)

# The package builder owns its dependencies and defaults to four jobs.
package:
	@"$(REPO)/packaging/linux/build.sh" $(if $(requested_jobs),--jobs "$(requested_jobs)")

# Checks that run the recompiler wait for its build, so that they do not hold a job while Cargo has its lock.
# That chain takes the longest, so the other checks give way to it.
CORE_CHECKS := check-ppc-helpers check-recomp-flags check-hash check-asan check-shot-diff check-render-gate check-clean-stale check-spike check-skip-host \
	check-host-header check-windows check-platform check-bench check-guard-tool check-behavior check-changed-select check-sched-races check-contexts check-threads \
	check-fsa-races check-switch-races
CORE_RUST_CHECKS := check-ppc-diff check-ppc-diff-pgo check-setup check-backend check-microbench
ifneq ($(filter Linux-x86_64 Linux-aarch64,$(shell uname -s)-$(shell uname -m)),)
CORE_RUST_CHECKS += check-ppc-diff-llvm
endif
# The rest of `check` except check-vulkan. These need the host's libraries, but no GPU.
HOST_CHECKS := check-units check-ui check-latte check-rpx-source check-import-trace check-input check-fs check-h264 check-ndm check-offline \
	check-package check-ppc-interpreter check-shader-files check-surface check-host-workers check-compare-vtx check-shell
.PHONY: core-build core-rust core-checks core-rust-checks test-host
test-host:
	@$(MAKE) --no-print-directory -k -j$(JOBS) --output-sync=target -C tests $(HOST_CHECKS)
test-core core-build core-rust: export CARGO_BUILD_JOBS ?= $(JOBS)
test-core:
	@$(MAKE) --no-print-directory -j$(JOBS) --output-sync=target core-rust core-checks core-rust-checks
# Cargo schedules its own jobs, and the tests run make themselves, so neither takes this make's job options.
core-build:
	MAKEFLAGS= MFLAGS= cargo test --locked --no-run
core-rust: core-build
	MAKEFLAGS= MFLAGS= cargo test --locked
core-checks:
	nice $(MAKE) -C tests $(CORE_CHECKS)
core-rust-checks: core-build
	$(MAKE) -C tests $(CORE_RUST_CHECKS)

# Enters the Nix dev shell so all suites can build; on non-Nix hosts run python3 tests/bench/run_microbench.py directly.
bench-micro:
	@$(SHELL_WRAP) python3 "$(REPO)/tests/bench/run_microbench.py" $(BENCH_ARGS)

test-ui:
	@$(if $(requested_jobs),JOBS="$(requested_jobs)") "$(REPO)/scripts/check.sh" --ui

test:
	@$(if $(requested_jobs),JOBS="$(requested_jobs)") "$(REPO)/scripts/check.sh"

shell:
	@exec $(SHELL_WRAP)

clean-intermediates:
	@set -e; for dir in "$(OUT)"/bundles/*/build "$(OUT)/root" "$(OUT)/iosu"; do \
	  [ -f "$$dir/Makefile" ] || continue; \
	  [ "$$(head -n 1 "$$dir/Makefile")" = '# Generated by rpxrecomp' ] || continue; \
	  $(MAKE) -C "$$dir" -f Makefile clean-intermediates; \
	done
	@du -sh "$(OUT)" 2>/dev/null || true
