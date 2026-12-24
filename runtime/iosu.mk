# Builds IOSU processes recompiled by rpxrecomp iosu as iosu.so, which the host program (host.mk)
# loads, or iosu.dll with a MinGW CC. Included from the generated Makefile, which sets RUNTIME.
CC ?= cc
OPT ?= -O1
CFLAGS := $(OPT) -std=gnu2x -fno-strict-aliasing -fwrapv -w -fPIC -fvisibility=hidden -I$(RUNTIME) -I.

iosu_tables.o: CFLAGS += -DIOSU_BUILD_ID='"$(shell sha256sum $(RUNTIME)/iosu_abi.h $(RUNTIME)/arm.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

OBJECTS := $(CODE:.c=.o) iosu_tables.o

.SECONDARY:

ifneq ($(findstring mingw,$(shell $(CC) -dumpmachine)),)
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
all: iosu.so
endif

iosu.so: $(OBJECTS) $(RUNTIME)/iosu.mk
	$(CC) -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS)
	@$(RPX_RECORD)

# The runtime's symbols come from cafe.exe's import library.
iosu.dll: $(OBJECTS) $(RUNTIME)/iosu.mk $(HOST)/libcafe.dll.a
	$(CC) -shared -o $@ $(OBJECTS) $(call shell_quote,$(HOST)/libcafe.dll.a) $(LDFLAGS)
	@$(RPX_RECORD)

%.o: %.c decls.h $(RUNTIME)/arm.h $(RUNTIME)/iosu_abi.h $(RUNTIME)/iosu.mk Makefile
	$(CC) $(CFLAGS) -c -o $@ $<
	@$(RPX_RECORD)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(CODE) $(OBJECTS) iosu_tables.c decls.h Makefile)
