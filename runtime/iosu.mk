# Compiles the LLVM IR of IOSU processes recompiled by rpxrecomp iosu into iosu.so, which the host program
# (host.mk) loads, or into iosu.dll for Windows (target.mk). Included from the generated Makefile, which sets
# RUNTIME.
include $(RUNTIME)/target.mk
OPT ?= -O1

LLVM_FLAGS := --target=$(TARGET_MACHINE) $(OPT) -Wno-override-module $(if $(WINDOWS),,-fPIC) -x ir
OBJECTS := $(CODE:.ll=.$(OBJ))
IOSU_BUILD_ID = $(shell sha256sum $(RUNTIME)/iosu_abi.h $(RUNTIME)/arm.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
# IOS_MEM_BASE in arm.h.
IOS_BASE := $(if $(WINDOWS),1133871366144,34359738368)
.SECONDARY:

.PHONY: all FORCE
ifdef WINDOWS
all: iosu.dll

# host.mk writes it with cafe.exe, as recomp.mk does. RPX_SKIP_HOST links against the one that is there.
ifeq ($(RPX_SKIP_HOST),)
$(HOST)/libcafe.dll.a: FORCE
	$(MAKE) -f $(RUNTIME)/host.mk RUNTIME=$(RUNTIME) $(HOST_ARG)
endif
else
all: iosu.so
endif

# As in recomp.mk, the host brings what the code calls.
iosu.so: $(OBJECTS) $(RUNTIME)/iosu.mk
	$(CLANG) --target=$(TARGET_MACHINE) -nostdlib -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS)
	@$(RPX_RECORD)

iosu.dll: $(OBJECTS) $(RUNTIME)/iosu.mk $(HOST)/libcafe.dll.a
	$(CXX) -shared -o $@ $(OBJECTS) $(call shell_quote,$(HOST)/libcafe.dll.a) $(LDFLAGS)
	@$(RPX_RECORD)

%.$(OBJ): %.ll $(RUNTIME)/arm.h $(RUNTIME)/iosu_abi.h $(RUNTIME)/iosu.mk Makefile
	sed -e 's/@IOS_BASE@/$(IOS_BASE)/' -e 's/@BUILD_ID@/$(IOSU_BUILD_ID)/' $< | $(CLANG) $(LLVM_FLAGS) -c -o $@ -
	@$(RPX_RECORD)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(CODE) $(OBJECTS) Makefile)
