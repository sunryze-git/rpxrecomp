# What recomp.mk and iosu.mk compile with and for, and the host that runs their output.
# RPX_TARGET=x86_64-w64-windows-gnu builds for the Windows host.
CLANG ?= clang
RPX_TARGET ?= $(shell $(CLANG) -dumpmachine)
HOST ?= $(if $(value CAFE_BUILD_ROOT),$(value CAFE_BUILD_ROOT)/host,$(abspath $(RUNTIME)/../build/recomp/host))
# HOST can name the output directory: the shell and the submake take it as it is.
shell_quote = '$(subst ','\'',$(1))'
HOST_ARG = $(call shell_quote,HOST=$(subst $$,$$$$,$(HOST)))

TARGET_MACHINE := $(RPX_TARGET)
ifeq ($(filter host clean-intermediates,$(MAKECMDGOALS)),)
ifeq ($(TARGET_MACHINE),)
$(error Programs are compiled with Clang, which is not on PATH. Install it)
endif
ifeq ($(and $(findstring linux,$(TARGET_MACHINE)),$(filter x86_64-% aarch64-%,$(TARGET_MACHINE)))$(filter x86_64-%-windows-gnu,$(TARGET_MACHINE)),)
$(error Programs can be compiled for x86-64 and ARM64 Linux and for x86-64 Windows, not for $(TARGET_MACHINE))
endif
endif
WINDOWS := $(findstring windows,$(TARGET_MACHINE))
ARM64 := $(filter aarch64-%,$(TARGET_MACHINE))
# Make must not take a kept build's Linux objects for Windows ones.
OBJ := $(if $(WINDOWS),obj,o)
