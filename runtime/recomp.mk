# Builds a recompiled program as a shared object, $(APP).so, which the host program (host.mk)
# runs, and $(APP), a script that runs it. Included from the generated Makefile, which sets RUNTIME
# and may set APP.
CC ?= cc
OPT ?= -O1
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)

# The highest x86-64 level this CPU runs. x86-64-v3 (AVX2, FMA, BMI2) inlines fma and nearbyint and
# x86-64-v2 inlines nearbyint; libm gives the same results where they are not inlined. Set MARCH to
# build for another machine; the host refuses a program built for a level its CPU lacks.
LEVEL_PROBE = p=$$(mktemp) && printf 'int main(void){return !__builtin_cpu_supports("%s");}' $(1) | $(CC) -x c -o $$p - 2>/dev/null && $$p && echo y; rm -f $$p
ifeq ($(origin MARCH),undefined)
MARCH := $(if $(shell $(call LEVEL_PROBE,x86-64-v3)),-march=x86-64-v3,$(if $(shell $(call LEVEL_PROBE,x86-64-v2)),-march=x86-64-v2,-march=x86-64))
endif

# Hidden symbols keep the code table and calls between functions free of GOT and PLT indirection.
# -fno-math-errno inlines sqrt. -frounding-math keeps the compiler from turning -fma(a, b, -c) into
# vfnmadd, which rounds after the negation and differs under fesetround upward or downward. Never add
# -ffast-math, -fno-signed-zeros, -ffinite-math-only or -ffp-contract=fast: they change guest-visible
# results. -Wp,-U_FORTIFY_SOURCE undoes the -D that the Nix cc wrapper appends after these flags,
# which slows the generated code by about 20%.
CFLAGS := $(OPT) $(MARCH) -std=gnu2x -fno-strict-aliasing -fwrapv -ffp-contract=off -fno-math-errno \
	-frounding-math -Wp,-U_FORTIFY_SOURCE -w -fPIC -fvisibility=hidden -DPPC_MEM_BASE=$(MEM_BASE)ull \
	-I$(RUNTIME) -I.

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
	@$(RPX_RECORD)

$(APP): $(APP).so
	printf '#!/bin/sh\nexec %s "$$(dirname "$$0")/%s" "$$@"\n' '$(HOST)/cafe' '$(notdir $(APP)).so' >$@
	chmod +x $@
	@$(RPX_RECORD)

# The Makefile holds MEM_BASE, which the code is compiled with.
%.o: %.c recomp_funcs.h $(RUNTIME)/ppc.h $(RUNTIME)/recomp_abi.h $(RUNTIME)/recomp.mk Makefile
	$(CC) $(CFLAGS) -c -o $@ $<
	@$(RPX_RECORD)

recomp_image.o: recomp_image.S $(BLOBS)
	$(CC) -c -o $@ $<
	@$(RPX_RECORD)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(CODE) $(BLOBS) $(OBJECTS) recomp_tables.c recomp_image.S recomp_funcs.h Makefile)
