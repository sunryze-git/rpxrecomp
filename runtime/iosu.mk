# Builds IOSU processes recompiled by rpxrecomp iosu as iosu.so, which the host program (host.mk)
# loads. Included from the generated Makefile, which sets RUNTIME.
CC ?= cc
OPT ?= -O1
CFLAGS := $(OPT) -std=gnu2x -fno-strict-aliasing -fwrapv -w -fPIC -fvisibility=hidden -I$(RUNTIME) -I.

CODE := $(wildcard code_*.c)
OBJECTS := $(CODE:.c=.o) iosu_tables.o iosu_image.o

.SECONDARY:

all: iosu.so

iosu.so: $(OBJECTS) $(RUNTIME)/iosu.mk
	$(CC) -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS)

%.o: %.c decls.h $(RUNTIME)/arm.h $(RUNTIME)/iosu_abi.h $(RUNTIME)/iosu.mk Makefile
	$(CC) $(CFLAGS) -c -o $@ $<

iosu_image.o: iosu_image.S $(wildcard seg_*.bin)
	$(CC) -c -o $@ $<
