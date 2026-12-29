# Compiles a recompiled program's LLVM IR into a shared object, $(APP).so, which the host program (host.mk)
# runs, and $(APP), a script that runs it. Included from the generated Makefile, which sets RUNTIME and may
# set APP. With RPX_TARGET=x86_64-w64-windows-gnu it builds $(APP).dll for the Windows host instead.
include $(RUNTIME)/target.mk
# Use OPT=-O1 for faster rebuilds at the cost of slower guest execution.
OPT ?= -O2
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

# The highest level that this CPU runs. x86-64-v3 (AVX2, FMA, BMI2) inlines fma and nearbyint and x86-64-v2
# inlines nearbyint; libm gives the same results where they are not inlined. Set MARCH to build for another
# machine; the host refuses a program built for a level its CPU lacks.
ifeq ($(origin MARCH),undefined)
include $(RUNTIME)/march.mk
MARCH := -march=$(or $(firstword $(filter-out %+rcpc,$(CPU_LEVELS))),$(if $(ARM64),armv8-a,x86-64))
endif

LLVM_FLAGS := --target=$(TARGET_MACHINE) $(OPT) $(MARCH) -Wno-override-module $(if $(WINDOWS),,-fPIC) \
	$(if $(ARM64),-mno-outline-atomics) -x ir
OBJECTS := $(CODE:.ll=.$(OBJ))

# What the tables tell the host about the build. The levels are numbered as in recomp_abi.h.
RECOMP_BUILD_ID = $(shell sha256sum $(RUNTIME)/recomp_abi.h $(RUNTIME)/ppc.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
TARGET_MACROS = $(shell $(CLANG) --target=$(TARGET_MACHINE) $(MARCH) -dM -E -x c++ /dev/null)
has_all = $(if $(filter-out $(TARGET_MACROS),$(1)),,$(2))
LEVEL = $(or $(call has_all,__AVX2__ __FMA__ __BMI2__,3),$(call has_all,__SSE4_2__ __POPCNT__,2),$(call has_all,__ARM_FEATURE_ATOMICS,2),1)
# Windows loads DLLs at their preferred bases, which MinGW puts between 4 and 16 GiB, where the guest
# address spaces are on Linux: there they sit 1 TiB higher.
GUEST_BASE = $(shell echo $$(($(MEM_BASE) + $(if $(WINDOWS),0x10000000000,0))))
# The generated IR is the same for every target. ARM64 takes the paths behind @arm64 (llvm_helpers.ll) and has
# no vzeroupper to turn off.
IR_EDITS = $(if $(ARM64),-e '/^@arm64 = /s/false/true/' -e 's/"target-features"="-vzeroupper"//')
recomp_tables.$(OBJ) recomp_memory.$(OBJ): private IR_EDITS = -e 's/@GUEST_BASE@/$(GUEST_BASE)/' -e 's/@LEVEL@/$(LEVEL)/' \
	-e 's/@ARCH@/$(if $(ARM64),arm64,x86)/' -e 's/@BUILD_ID@/$(RECOMP_BUILD_ID)/'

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
# Only the recompiler's private game Makefile opts in. Custom recipes may depend on inputs beyond the
# generated sources.
unexport RPX_OBJECT_BUILD
ifeq ($(origin RPX_CACHE_BUILD) $(origin LLVM_FLAGS),file file)
$(APP).so: private export RPX_OBJECT_BUILD := $(RPX_CACHE_BUILD)
$(APP).so: private export RPX_OBJECT_LLVM_FLAGS := $(LLVM_FLAGS)
endif
$(APP).so: FORCE
	+@python3 "$(RUNTIME)/bundle_build.py" "$(MAKE)" "$@" "$(RUNTIME)" "$(CLANG)" "$(TARGET_MACHINE)" "$(OPT)" "$(MARCH)" "$(MEM_BASE)"
	@if test -e "$@.build.json"; then stamp=$$($(call RPX_STAMP,$@.build.json)) && { grep -Fqx -- "$$stamp" .rpxrecomp-files 2>/dev/null || printf '%s\n' "$$stamp" >> .rpxrecomp-files; }; fi
else
# The host brings the libraries that the code calls, so linking takes no files of the system.
$(APP).so: $(OBJECTS) $(RUNTIME)/recomp.mk
	$(call RPX_PROGRESS_LINE,link)
	$(CLANG) --target=$(TARGET_MACHINE) -nostdlib -shared -Wl,-z,now -Wl,-Bsymbolic -o '$@' $(OBJECTS)
	@$(RPX_RECORD)

endif

# A DLL resolves every symbol when it is linked: the runtime's come from cafe.exe's import library, and the C
# library's from the compiler that linked cafe.exe.
$(APP).dll: $(OBJECTS) $(RUNTIME)/recomp.mk $(HOST)/libcafe.dll.a
	$(CXX) -shared -o '$@' $(OBJECTS) $(call shell_quote,$(HOST)/libcafe.dll.a) $(LDFLAGS)
	@$(RPX_RECORD)

$(APP): Makefile $(RUNTIME)/recomp.mk | $(APP).so
	printf '#!/bin/sh\nexec %s "$$(dirname "$$0")/%s" "$$@"\n' $(call shell_quote,$(call shell_quote,$(CAFE))) '$(notdir $(APP)).so' >'$@'
	chmod +x '$@'
	@$(RPX_RECORD)

# Only these have values from the Makefile.
recomp_tables.$(OBJ) recomp_memory.$(OBJ): Makefile
%.$(OBJ): %.ll $(RUNTIME)/ppc.h $(RUNTIME)/recomp_abi.h $(RUNTIME)/recomp.mk
	$(if $(IR_EDITS),sed $(IR_EDITS) $< | $(CLANG) $(LLVM_FLAGS) -c -o $@ -,$(CLANG) $(LLVM_FLAGS) -c -o $@ $<)
	@$(RPX_RECORD)
	$(call RPX_PROGRESS_LINE,object)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(CODE) $(OBJECTS) Makefile)
