# Single entry point for building, running, and testing the Wii U static recompiler and host runtime.
# Automatically enters the recomp Nix dev shell via scripts/shell.sh when needed.
REPO := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SHELL_WRAP := $(REPO)/scripts/shell.sh
OUT ?= $(REPO)/build/recomp
HOST := $(OUT)/host
RPXRECOMP := $(REPO)/target/release/rpxrecomp
JOBS ?= $(shell nproc)

.PHONY: all host recompiler system run test shell clean-intermediates help

all: host

help:
	@printf '%s\n' \
	  'Targets (run as `make <target>`):' \
	  '  host                 Build rpxrecomp and the graphical host $(HOST)/cafe' \
	  '  recompiler           Build only the Rust rpxrecomp binary' \
	  '  system               Build host, IOSU, root, and system titles into $(OUT)' \
	  '                       (uses local dumps; pass SETUP_ARGS="--keep-build" or "--title menu")' \
	  '  run                  Build host if needed and run $(HOST)/cafe (pass ARGS=...)' \
	  '  test                 Run the Rust + C++ + Vulkan unit test suite' \
	  '  shell                Open an interactive recomp dev shell' \
	  '  clean-intermediates  Remove intermediate C/object files from $(OUT) bundles'

recompiler:
	@$(SHELL_WRAP) cargo build --release --manifest-path $(REPO)/Cargo.toml

host: recompiler
	@$(SHELL_WRAP) $(MAKE) -f $(REPO)/runtime/host.mk HOST=$(HOST) -j$(JOBS)

system:
	@$(REPO)/scripts/setup.sh --out $(OUT) $(SETUP_ARGS)

run: host
	@$(SHELL_WRAP) $(HOST)/cafe $(ARGS)

test:
	@$(REPO)/scripts/check.sh

shell:
	@exec $(SHELL_WRAP)

clean-intermediates:
	@rm -rf $(OUT)/bundles/*/build
	@for dir in $(OUT)/root $(OUT)/iosu; do \
	  [ -d "$$dir" ] || continue; \
	  find "$$dir" -maxdepth 1 -type f \( -name '*.c' -o -name '*.o' -o -name '*.S' -o -name '*.bin' -o -name 'decls.h' -o -name 'recomp_funcs.h' -o -name 'Makefile' \) -delete; \
	done
	@du -sh $(OUT) 2>/dev/null || true
