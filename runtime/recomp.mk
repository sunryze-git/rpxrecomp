# Builds a recompiled program as a shared object, $(APP).so, which the host program (host.mk)
# runs, and $(APP), a script that runs it. Included from the generated Makefile, which sets RUNTIME
# and may set APP.
CC ?= cc
OPT ?= -O1
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
# Hidden symbols keep the code table and calls between functions free of GOT and PLT indirection.
CFLAGS := $(OPT) -std=gnu2x -fno-strict-aliasing -fwrapv -ffp-contract=off -w -fPIC -fvisibility=hidden \
	-DPPC_MEM_BASE=$(MEM_BASE)ull -I$(RUNTIME) -I.

CODE := $(wildcard code_*.c)
OBJECTS := $(CODE:.c=.o) recomp_tables.o recomp_image.o

APP ?= app

# Never delete files make considers intermediate: on 2026-11-28 a build removed two runtime sources.
.SECONDARY:

all: $(APP) $(APP).so host
.PHONY: all host

host:
	$(MAKE) -f $(RUNTIME)/host.mk RUNTIME=$(RUNTIME) HOST=$(HOST)

$(APP).so: $(OBJECTS) $(RUNTIME)/recomp.mk
	$(CC) -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS) -lm

$(APP): $(APP).so
	printf '#!/bin/sh\nexec %s "$$(dirname "$$0")/%s" "$$@"\n' '$(HOST)/cafe' '$(notdir $(APP)).so' >$@
	chmod +x $@

# The Makefile holds MEM_BASE, which the code is compiled with.
%.o: %.c recomp_funcs.h $(RUNTIME)/ppc.h $(RUNTIME)/recomp_abi.h $(RUNTIME)/recomp.mk Makefile
	$(CC) $(CFLAGS) -c -o $@ $<

recomp_image.o: recomp_image.S $(wildcard sec_*.bin)
	$(CC) -c -o $@ $<
