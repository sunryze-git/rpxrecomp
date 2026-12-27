# Builds a recompiled program as a shared object, $(APP).so, which the host program (host.mk)
# runs, and $(APP), a script that runs it. Included from the generated Makefile, which sets RUNTIME
# and may set APP. With a MinGW CC it builds $(APP).dll for the Windows host instead.
CC ?= cc
# Use OPT=-O1 for faster rebuilds at the cost of slower guest execution.
OPT ?= -O2
HOST ?= $(if $(value CAFE_BUILD_ROOT),$(value CAFE_BUILD_ROOT)/host,$(abspath $(RUNTIME)/../build/recomp/host))
# HOST can name the output directory: the shell and the submake take it as it is.
shell_quote = '$(subst ','\'',$(1))'
HOST_ARG = $(call shell_quote,HOST=$(subst $$,$$$$,$(HOST)))
# What the script runs. A package names its image, whose files are mounted somewhere else each time.
ifndef CAFE
CAFE := $(HOST)/cafe
# A desktop-free installation may have only the SDL host.
ifneq ($(RPX_SKIP_HOST),)
ifeq ($(shell test ! -x $(call shell_quote,$(CAFE)) && test -x $(call shell_quote,$(HOST)/rpx-runtime) && echo sdl),sdl)
CAFE := $(HOST)/rpx-runtime
endif
endif
endif
TARGET_MACHINE := $(shell $(CC) -dumpmachine)
WINDOWS := $(findstring mingw,$(TARGET_MACHINE))

# The highest x86-64 level this CPU runs. x86-64-v3 (AVX2, FMA, BMI2) inlines fma and nearbyint and
# x86-64-v2 inlines nearbyint; libm gives the same results where they are not inlined. Set MARCH to
# build for another machine; the host refuses a program built for a level its CPU lacks.
LEVEL_PROBE = p=$$(mktemp) && printf 'int main(void){return !__builtin_cpu_supports("%s");}' $(1) | $(CC) -x c -o "$$p" - 2>/dev/null && "$$p" && echo y; rm -f "$$p"
ifeq ($(origin MARCH),undefined)
ifeq ($(findstring aarch64,$(TARGET_MACHINE))$(WINDOWS),aarch64)
LSE_PROBE := $(shell p=$$(mktemp) && printf '#include <sys/auxv.h>\nint main(void){return !(getauxval(AT_HWCAP) & (1ul << 8));}\n' | \
	$(CC) -x c -o $$p - 2>/dev/null && $$p 2>/dev/null && echo y; rm -f $$p)
MARCH := -march=armv8-a$(if $(LSE_PROBE),+lse)
else ifneq ($(findstring x86_64,$(TARGET_MACHINE)),x86_64)
# Other architectures build for the compiler's default target.
MARCH :=
else ifdef WINDOWS
# The probe cannot run a Windows program.
MARCH := -march=x86-64
else
MARCH := $(if $(shell $(call LEVEL_PROBE,x86-64-v3)),-march=x86-64-v3,$(if $(shell $(call LEVEL_PROBE,x86-64-v2)),-march=x86-64-v2,-march=x86-64))
endif
endif

ifdef WINDOWS
# Windows loads DLLs at their preferred bases, which MinGW puts between 4 and 16 GiB, where the guest
# address spaces are on Linux: there they sit 1 TiB higher. arm.h does the same for IOSU's.
GUEST_BASE = ($(MEM_BASE)ull + 0x10000000000ull)
else
GUEST_BASE = $(MEM_BASE)ull
endif

# Hidden symbols keep the code table and calls between functions free of GOT and PLT indirection.
# -fno-math-errno inlines sqrt. -frounding-math keeps the compiler from turning -fma(a, b, -c) into
# vfnmadd, which rounds after the negation and differs under fesetround upward or downward. Never add
# -ffast-math, -fno-signed-zeros, -ffinite-math-only or -ffp-contract=fast: they change guest-visible
# results. -Wp,-U_FORTIFY_SOURCE undoes the -D that the Nix cc wrapper appends after these flags,
# which slows the generated code by about 20%.
CFLAGS := $(OPT) $(MARCH) -std=gnu2x -fno-strict-aliasing -fwrapv -ffp-contract=off -fno-math-errno \
	-frounding-math -Wp,-U_FORTIFY_SOURCE -w -fPIC -fvisibility=hidden -DPPC_MEM_BASE='$(GUEST_BASE)' \
	-I$(RUNTIME) -I.

# Profile-guided builds with GCC, per title (docs/usage.md): PGO=generate builds a program that
# writes .gcda profiles beside its objects when it exits normally, and PGO=use rebuilds from them.
# Both use link-time optimization, so the link takes the flags too. Rebuild with make -B when PGO
# changes: objects do not depend on it.
ifdef PGO
ifneq ($(PGO),$(filter generate use,$(firstword $(PGO))))
$(error PGO must be generate or use)
endif
PGO_GCC := $(shell printf '\043if defined __GNUC__ && !defined __clang__\ngcc\n\043endif\n' | $(CC) -E -P -x c - 2>/dev/null)
ifneq ($(strip $(PGO_GCC)),gcc)
$(error PGO needs GCC)
endif
ifeq ($(findstring linux,$(TARGET_MACHINE)),)
$(error PGO builds Linux bundles only)
endif
PGO_FLAGS_generate := -fprofile-generate -fprofile-update=prefer-atomic
PGO_FLAGS_use := -fprofile-use -fprofile-correction
PGO_FLAGS := -flto=auto $(PGO_FLAGS_$(PGO))
CFLAGS += $(PGO_FLAGS)
PGO_LINK := $(OPT) $(PGO_FLAGS)
endif

# Also when every function was left to C: the build still records Clang's version.
ifdef RPX_LLVM
ifeq ($(and $(findstring linux,$(TARGET_MACHINE)),$(filter x86_64-% aarch64-%,$(TARGET_MACHINE))),)
$(error The LLVM backend builds x86-64 and ARM64 Linux bundles only. Recompile with --backend c)
endif
ifdef PGO
$(error PGO needs the C backend. Recompile with --backend c)
endif
ifeq ($(shell command -v clang 2>/dev/null),)
$(error The LLVM backend needs clang on PATH. Install it or recompile with --backend c)
endif
endif
RECOMP_BUILD_ID := $(shell sha256sum $(RUNTIME)/recomp_abi.h $(RUNTIME)/ppc.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
CFLAGS += -DRECOMP_BUILD_ID='"$(RECOMP_BUILD_ID)"'
LLVM_FLAGS := --target=$(TARGET_MACHINE) $(OPT) $(MARCH) -Wno-override-module -fPIC -x ir

OBJECTS := $(LLVM_CODE:.ll=.o) $(CODE:.c=.o) recomp_tables.o

# Cafe sets RPX_PROGRESS to follow a build: one line when make starts, one per object and one at the link.
RPX_PROGRESS_LINE = $(if $(RPX_PROGRESS),@echo 'rpx-progress: $(1)')
ifeq ($(RPX_INNER),)
ifneq ($(RPX_PROGRESS),)
ifeq ($(filter host clean clean-intermediates,$(MAKECMDGOALS)),)
$(info rpx-progress: build $(words $(OBJECTS)))
endif
endif
endif

APP ?= app

# Never delete files make considers intermediate: on 2026-11-28 a build removed two runtime sources.
.SECONDARY:

.PHONY: all host FORCE
ifdef WINDOWS
all: $(APP).dll $(if $(RPX_SKIP_HOST),,host)
host: $(HOST)/libcafe.dll.a

# host.mk writes it with cafe.exe. Make checks its time after the recipe, so a DLL relinks only when
# it changed. RPX_SKIP_HOST links against the one that is there.
ifeq ($(RPX_SKIP_HOST),)
$(HOST)/libcafe.dll.a: FORCE
	$(MAKE) -f $(RUNTIME)/host.mk RUNTIME=$(RUNTIME) $(HOST_ARG)
endif
else
all: $(APP) $(APP).so $(if $(RPX_SKIP_HOST),,host)

host:
	$(MAKE) -f $(RUNTIME)/host.mk RUNTIME=$(RUNTIME) $(HOST_ARG)
endif

ifeq ($(RPX_INNER),)
# Only the recompiler's private game Makefile opts in. Custom recipes and
# profile builds may depend on inputs beyond the generated sources.
unexport RPX_OBJECT_BUILD
ifeq ($(origin RPX_CACHE_BUILD) $(origin CFLAGS) $(origin LLVM_FLAGS),file file file)
ifeq ($(strip $(PGO)$(CCACHE)),)
$(APP).so: private export RPX_OBJECT_BUILD := $(RPX_CACHE_BUILD)
$(APP).so: private export RPX_OBJECT_CFLAGS := $(CFLAGS)
$(APP).so: private export RPX_OBJECT_LLVM_FLAGS := $(LLVM_FLAGS)
endif
endif
$(APP).so: FORCE
	+@python3 "$(RUNTIME)/bundle_build.py" "$(MAKE)" "$@" "$(RUNTIME)" "$(CC)" "$(OPT)" "$(MARCH)" "$(MEM_BASE)" "$(PGO)"
	@if test -e "$@.build.json"; then stamp=$$($(call RPX_STAMP,$@.build.json)) && { grep -Fqx -- "$$stamp" .rpxrecomp-files 2>/dev/null || printf '%s\n' "$$stamp" >> .rpxrecomp-files; }; fi
else
$(APP).so: $(OBJECTS) $(RUNTIME)/recomp.mk
	$(call RPX_PROGRESS_LINE,link)
	$(CC) $(PGO_LINK) -shared -Wl,-z,now -Wl,-Bsymbolic -o '$@' $(OBJECTS) -lm
	@$(RPX_RECORD)

endif

# A DLL resolves every symbol when it is linked: the runtime's come from cafe.exe's import library.
$(APP).dll: $(OBJECTS) $(RUNTIME)/recomp.mk $(HOST)/libcafe.dll.a
	$(CC) -shared -o '$@' $(OBJECTS) $(call shell_quote,$(HOST)/libcafe.dll.a) $(LDFLAGS)
	@$(RPX_RECORD)

$(APP): Makefile $(RUNTIME)/recomp.mk | $(APP).so
	printf '#!/bin/sh\nexec %s "$$(dirname "$$0")/%s" "$$@"\n' $(call shell_quote,$(call shell_quote,$(CAFE))) '$(notdir $(APP)).so' >'$@'
	chmod +x '$@'
	@$(RPX_RECORD)

# The build driver forces a rebuild on slot or flag changes. Otherwise only
# the tables need the entire module list.
$(CODE:.c=.o) recomp_tables.o: private export CCACHE_EXTRAFILES := $(RUNTIME)/recomp_abi.h$(if $(CCACHE_EXTRAFILES),:$(CCACHE_EXTRAFILES))
ifdef WINDOWS
$(CODE:.c=.o): Makefile
endif
recomp_tables.o: recomp_funcs.h $(MODULE_HEADERS) Makefile
# The generated IR is the same for both targets. ARM64 takes the paths behind @arm64 (llvm_helpers.ll) and
# has no vzeroupper to turn off.
%.o: %.ll $(RUNTIME)/ppc.h $(RUNTIME)/recomp_abi.h $(RUNTIME)/recomp.mk
ifneq ($(filter aarch64-%,$(TARGET_MACHINE)),)
	sed -e '/^@arm64 = /s/false/true/' -e 's/"target-features"="-vzeroupper"//' $< | \
		clang $(LLVM_FLAGS) -c -o $@ -
else
	clang $(LLVM_FLAGS) -c -o $@ $<
endif
	@$(RPX_RECORD)
	$(call RPX_PROGRESS_LINE,object)

%.o: %.c $(RUNTIME)/ppc.h $(RUNTIME)/recomp_abi.h $(RUNTIME)/recomp.mk
	$(CCACHE) $(CC) $(CFLAGS) -c -o $@ $<
	@$(RPX_RECORD)
	$(call RPX_PROGRESS_LINE,object)

ifeq ($(PGO),use)
# Without a profile GCC builds an ordinary LTO program, silently under -w.
$(OBJECTS): | pgo-profile
.PHONY: pgo-profile
pgo-profile:
	@ls *.gcda >/dev/null 2>&1 || { echo 'PGO=use: no .gcda profile here; build with PGO=generate and run the title first' >&2; exit 1; }
endif

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(LLVM_CODE) $(CODE) $(MODULE_HEADERS) $(OBJECTS) $(wildcard code_*.c code_*.o) recomp_tables.c recomp_funcs.h Makefile)
