# Builds IOSU processes recompiled by rpxrecomp iosu as iosu.so, which the host program (host.mk)
# loads, or iosu.dll with a MinGW CC. Included from the generated Makefile, which sets RUNTIME.
CC ?= cc
OPT ?= -O1
TARGET_MACHINE := $(shell $(CC) -dumpmachine)
WINDOWS := $(or $(findstring mingw,$(TARGET_MACHINE)),$(findstring windows,$(TARGET_MACHINE)))
TARGET := $(if $(WINDOWS),x86_64-w64-windows-gnu,$(TARGET_MACHINE))
ifeq ($(shell command -v clang 2>/dev/null),)
$(error Building IOSU bundles requires clang on PATH)
endif
IOSU_BUILD_ID := $(shell sha256sum $(RUNTIME)/iosu_abi.h $(RUNTIME)/arm.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
OBJECTS := $(LLVM_CODE:.ll=.o) iosu_tables.o
LLVM_FLAGS := --target=$(TARGET) $(OPT) -Wno-override-module -x ir
.SECONDARY:

ifdef WINDOWS
# Mirror IOS_MEM_BASE in arm.h and export only the two public globals.
TARGET_IR = -e 's/^@ios_mem_base = internal constant i64 .*/@ios_mem_base = internal constant i64 1133871366144/' \
            -e 's/^@iosu_\([a-z_]*\) = constant/@iosu_\1 = dllexport constant/'
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
# As in recomp.mk.
shell_quote = '$(subst ','\'',$(1))'
HOST_ARG = $(call shell_quote,HOST=$(subst $$,$$$$,$(HOST)))
all: iosu.dll

# host.mk writes it with cafe.exe, as recomp.mk does. RPX_SKIP_HOST links against the one that is there.
ifeq ($(RPX_SKIP_HOST),)
$(HOST)/libcafe.dll.a: FORCE
	$(MAKE) -f $(RUNTIME)/host.mk RUNTIME=$(RUNTIME) $(HOST_ARG)
endif
.PHONY: FORCE
else
LLVM_FLAGS += -fPIC
all: iosu.so
endif

iosu.so: $(OBJECTS) $(RUNTIME)/iosu.mk
	clang --target=$(TARGET) -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS)
	@$(RPX_RECORD)

# The runtime's symbols come from cafe.exe's import library.
iosu.dll: $(OBJECTS) $(RUNTIME)/iosu.mk $(HOST)/libcafe.dll.a
	clang --target=$(TARGET) -shared -o $@ $(OBJECTS) $(call shell_quote,$(HOST)/libcafe.dll.a) $(LDFLAGS)
	@$(RPX_RECORD)

%.o: %.ll $(RUNTIME)/arm.h $(RUNTIME)/iosu_abi.h $(RUNTIME)/iosu.mk Makefile
	sed $(TARGET_IR) -e 's/IOSU_BUILD_ID_*/$(IOSU_BUILD_ID)/' $< | clang $(LLVM_FLAGS) -c -o $@ -
	@$(RPX_RECORD)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(LLVM_CODE) $(OBJECTS) iosu_tables.ll Makefile)
