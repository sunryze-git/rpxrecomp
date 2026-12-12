# Builds IOSU processes recompiled by rpxrecomp iosu as iosu.so, which the host program (host.mk)
# loads. Included from the generated Makefile, which sets RUNTIME.
CC ?= cc
OPT ?= -O1
CFLAGS := $(OPT) -std=gnu2x -fno-strict-aliasing -fwrapv -w -fPIC -fvisibility=hidden -I$(RUNTIME) -I.

OBJECTS := $(CODE:.c=.o) iosu_tables.o iosu_image.o

.SECONDARY:

all: iosu.so

iosu.so: $(OBJECTS) $(RUNTIME)/iosu.mk
	$(CC) -shared -Wl,-z,now -Wl,-Bsymbolic -o $@ $(OBJECTS)
	@$(RPX_RECORD)

%.o: %.c decls.h $(RUNTIME)/arm.h $(RUNTIME)/iosu_abi.h $(RUNTIME)/iosu.mk Makefile
	$(CC) $(CFLAGS) -c -o $@ $<
	@$(RPX_RECORD)

iosu_image.o: iosu_image.S $(BLOBS)
	$(CC) -c -o $@ $<
	@$(RPX_RECORD)

.PHONY: clean-intermediates
clean-intermediates:
	@$(call RPX_CLEAN,$(CODE) $(BLOBS) $(OBJECTS) iosu_tables.c iosu_image.S decls.h Makefile)
