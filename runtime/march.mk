# CPU_LEVELS: the -march levels that this machine runs, best first, by the features Linux lists. It is empty
# when TARGET_MACHINE is another kind of machine. Included by host.mk and recomp.mk.
CPU_LEVELS :=
ifeq ($(shell uname -s 2>/dev/null)$(findstring linux,$(TARGET_MACHINE)),Linuxlinux)
ifeq ($(shell uname -m 2>/dev/null),$(firstword $(subst -, ,$(TARGET_MACHINE))))
CPU_FEATURES := $(shell grep -m1 -E '^(flags|Features)' /proc/cpuinfo 2>/dev/null)
# $(call CPU_LEVEL,level,features)
CPU_LEVEL = $(if $(filter-out $(CPU_FEATURES),$(2)),,$(1))
X86_64_V2 := cx16 lahf_lm pni popcnt sse4_1 sse4_2 ssse3
X86_64_V3 := $(X86_64_V2) abm avx avx2 bmi1 bmi2 f16c fma movbe xsave
ifneq ($(filter x86_64-%,$(TARGET_MACHINE)),)
CPU_LEVELS := $(call CPU_LEVEL,x86-64-v3,$(X86_64_V3)) $(call CPU_LEVEL,x86-64-v2,$(X86_64_V2)) x86-64
else ifneq ($(filter aarch64-%,$(TARGET_MACHINE)),)
# Linux calls LSE atomics. With LRCPC, an acquire load does not wait for earlier release stores.
CPU_LEVELS := $(call CPU_LEVEL,armv8-a+lse+rcpc,atomics lrcpc) $(call CPU_LEVEL,armv8-a+lse,atomics)
endif
endif
endif
