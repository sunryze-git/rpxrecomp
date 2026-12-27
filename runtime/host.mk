# Builds the host program, $(HOST)/cafe, that runs recompiled programs: cafe <bundle directory or
# .so>. Run by each bundle's Makefile (recomp.mk), or alone: make -f runtime/host.mk
# With a MinGW CXX (scripts/windows.sh) it builds $(HOST)/cafe.exe for Windows.
CXX ?= c++
RUNTIME ?= $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
RUNTIME := $(RUNTIME)
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
# HOST can name a program's output directory (recomp.mk), so recipes give it to the shell with
# shell_quote (texel-shaders.mk).
RUNTIME_PACKAGES := sdl3 vulkan shaderc zlib libssl libcrypto libavcodec libavutil
TARGET_MACHINE := $(shell $(CXX) -dumpmachine)
WINDOWS := $(findstring mingw,$(TARGET_MACHINE))
ifneq ($(findstring linux,$(TARGET_MACHINE)),)
ifneq ($(shell command -v mold),)
CMAKE_LINKER_TYPE ?= MOLD
endif
endif

# The best level that this CPU, by the features Linux lists, and the compiler both have. Set MARCH to build
# for another machine: cafe does not check its own level.
ifeq ($(origin MARCH),undefined)
MARCH :=
HOST_OS := $(shell uname -s 2>/dev/null)
HOST_ARCH := $(shell uname -m 2>/dev/null)
ifneq ($(findstring linux,$(TARGET_MACHINE)),)
ifeq ($(HOST_OS),Linux)
# $(call MARCH_IF,level,features)
MARCH_IF = $(if $(filter-out $(CPU_FEATURES),$(2)),,$(shell $(CXX) -march=$(1) -E -o - -x c++ /dev/null >/dev/null 2>&1 && echo -march=$(1)))
ifneq ($(filter aarch64-%,$(TARGET_MACHINE)),)
ifeq ($(HOST_ARCH),aarch64)
CPU_FEATURES := $(shell grep -m1 -E '^(flags|Features)' /proc/cpuinfo 2>/dev/null)
# Linux calls LSE atomics. With LRCPC, an acquire load does not wait for earlier release stores.
MARCH := $(or $(call MARCH_IF,armv8-a+lse+rcpc,atomics lrcpc),$(call MARCH_IF,armv8-a+lse,atomics))
endif
else ifneq ($(filter x86_64-%,$(TARGET_MACHINE)),)
ifeq ($(HOST_ARCH),x86_64)
CPU_FEATURES := $(shell grep -m1 -E '^(flags|Features)' /proc/cpuinfo 2>/dev/null)
X86_64_V2 := cx16 lahf_lm pni popcnt sse4_1 sse4_2 ssse3
X86_64_V3 := $(X86_64_V2) abm avx avx2 bmi1 bmi2 f16c fma movbe xsave
MARCH := $(or $(call MARCH_IF,x86-64-v3,$(X86_64_V3)),$(call MARCH_IF,x86-64-v2,$(X86_64_V2)),-march=x86-64)
endif
endif
endif
endif
endif

# -ffp-contract=off: GCC would use fma where MARCH has it, and results would then depend on the build machine.
CXXFLAGS := -O2 -g -std=c++20 -Wall -fno-strict-aliasing -ffp-contract=off -I$(RUNTIME) $(shell pkg-config --cflags $(RUNTIME_PACKAGES))
CXXFLAGS += $(MARCH)

RUNTIME_SOURCES := $(wildcard $(RUNTIME)/*.cpp)
ifdef WINDOWS
# format(printf) means msvcrt's printf to MinGW's GCC, but libstdc++ selects MinGW's C99 one, which
# takes %zu and %lld; Linux builds check the formats.
CXXFLAGS += -D_USE_MATH_DEFINES -D_POSIX_THREAD_SAFE_FUNCTIONS -Wno-format
endif
OBJECTS := $(patsubst $(RUNTIME)/%.cpp,$(HOST)/%.o,$(RUNTIME_SOURCES)) $(HOST)/version.o

.SECONDARY:

.PHONY: host runtime
# Qt generates and links the QML resources into the same executable as the runtime.
UI := $(abspath $(RUNTIME)/../ui)
UI_BUILD := $(abspath $(HOST))/qt

# Ninja tracks CMake files itself. Reconfigure only when the arguments or environment
# we supply change, since configuring also invalidates Qt's AUTOMOC work.
UI_CONFIG = -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_LINKER_TYPE=$(or $(CMAKE_LINKER_TYPE),DEFAULT) \
    -DCAFE_OBJECTS=$(call shell_quote,$(abspath $(OBJECTS))) -DCAFE_PACKAGES=$(call shell_quote,$(RUNTIME_PACKAGES))
# A prior MinGW build can cache an incompatible compiler and Qt prefix.
ifdef WINDOWS
UI_CONFIG += --fresh
endif
UI_STAMP = $(call shell_quote,$(HOST)/ui-configure.stamp)

host: $(OBJECTS)
	@set -- $(call shell_quote,$(UI)) $(UI_CONFIG) $(call shell_quote,$(CAFE_QML_DIR)) $(call shell_quote,$(CMAKE_PREFIX_PATH)) $(call shell_quote,$(PKG_CONFIG_SYSROOT_DIR)); \
	if ! test -f $(call shell_quote,$(UI_BUILD)/build.ninja) || ! test -f $(call shell_quote,$(UI_BUILD)/CMakeCache.txt) || \
	    ! printf '%s\n' "$$@" | cmp -s - $(UI_STAMP); then \
	    : >$(UI_STAMP) && \
	    cmake -S $(call shell_quote,$(UI)) -B $(call shell_quote,$(UI_BUILD)) $(UI_CONFIG) && \
	    printf '%s\n' "$$@" >$(UI_STAMP); \
	fi
	@cmake --build $(call shell_quote,$(UI_BUILD)) $(if $(JOBS),--parallel $(JOBS))

# The SDL frontend shares the runtime objects with Cafe. Guest libraries resolve their
# runtime calls against the executable, just as with CMake's ENABLE_EXPORTS.
runtime: $(HOST)/rpx-runtime

$(HOST)/rpx-runtime: $(OBJECTS) $(RUNTIME)/sdl/main.cpp
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -rdynamic -o $(call shell_quote,$@) $(foreach file,$^,$(call shell_quote,$(file))) \
	    $(shell pkg-config --libs $(RUNTIME_PACKAGES)) -lm -lpthread -ldl

# The .d file names its object as $(HOST)/name.o, which make expands. ccache would shorten the real path, and make
# would then not see that a header changed. It also lets worktrees share the object.
$(HOST)/%.o: $(RUNTIME)/%.cpp $(RUNTIME)/host.mk $(HOST)/cxxflags.stamp
	@mkdir -p $(call shell_quote,$(HOST))
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -MT '$$(HOST)/$*.o' -c -o $(call shell_quote,$@) $(call shell_quote,$<)

GX2_EMITTER_SOURCES := $(sort $(wildcard $(RUNTIME)/gx2_shader*.cpp $(RUNTIME)/gx2_shader*.h))
$(HOST)/gx2_vk_prewarm.o: $(GX2_EMITTER_SOURCES)
$(HOST)/gx2_vk_prewarm.o: CPPFLAGS += -DGX2_EMITTER_ID='"$(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

# The commit or tag, for people to tell builds apart. In a file of its own, so that a new commit only links
# Cafe again, and apart from the build IDs, so that compiled games stay valid. A tag may hold quotes, which
# would not survive the line below.
ifndef CAFE_VERSION
CAFE_VERSION := $(if $(wildcard $(RUNTIME)/../.git),$(shell git -C $(RUNTIME) describe --tags --always --abbrev=8 --dirty=-modified 2>/dev/null | grep -x "[[:alnum:]._+/-]*" || git -C $(RUNTIME) rev-parse --short=8 HEAD 2>/dev/null))
endif
VERSION_LINE := extern const char cafe_version[]; const char cafe_version[] = "$(or $(CAFE_VERSION),unknown)";
.PHONY: version
$(HOST)/version.cpp: version
	@mkdir -p $(call shell_quote,$(HOST))
	@echo '$(VERSION_LINE)' | cmp -s - $(call shell_quote,$@) || echo '$(VERSION_LINE)' >$(call shell_quote,$@)
$(HOST)/version.o: $(HOST)/version.cpp $(HOST)/cxxflags.stamp
	$(CXX) $(CXXFLAGS) -c -o $(call shell_quote,$@) $(call shell_quote,$<)

# Planning a frame's draws takes 44% less time in the micro-benchmark (plan_dependent). -O3 slows the CPU
# tiling and message queues a little, so the other files keep -O2.
$(HOST)/gx2_vk_raster.o: CXXFLAGS += -O3

# Guest arithmetic, with the rules recomp.mk gives recompiled code.
$(HOST)/ppc_interpreter.o: CXXFLAGS += -ffp-contract=off -fno-math-errno -frounding-math

RECOMP_ABI_SOURCES := $(RUNTIME)/recomp_abi.h $(RUNTIME)/ppc.h
$(HOST)/core.o: $(RECOMP_ABI_SOURCES)
$(HOST)/core.o: CPPFLAGS += -DRECOMP_BUILD_ID='"$(shell sha256sum $(RECOMP_ABI_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

IOSU_ABI_SOURCES := $(RUNTIME)/iosu_abi.h $(RUNTIME)/arm.h
$(HOST)/iosu.o: $(IOSU_ABI_SOURCES)
$(HOST)/iosu.o: CPPFLAGS += -DIOSU_BUILD_ID='"$(shell sha256sum $(IOSU_ABI_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

TEXEL_OBJDIR := $(HOST)
include $(RUNTIME)/texel-shaders.mk

# Rebuild objects when MARCH, CXX, or global flags change in a persistent HOST directory.
# Kept after texel-shaders.mk so shell_quote is defined, and marked phony only when the flags differ
# so dry runs (`make -n`) do not report unchanged objects as out of date.
HOST_FLAGS_LINE := $(CXX) $(TARGET_MACHINE) $(CPPFLAGS) $(CXXFLAGS)
.PHONY: cxxflags-changed
ifeq ($(shell printf '%s\n' $(call shell_quote,$(HOST_FLAGS_LINE)) | cmp -s - $(call shell_quote,$(HOST)/cxxflags.stamp) 2>/dev/null || echo y),y)
$(HOST)/cxxflags.stamp: cxxflags-changed
endif
$(HOST)/cxxflags.stamp:
	@mkdir -p $(call shell_quote,$(HOST))
	@printf '%s\n' $(call shell_quote,$(HOST_FLAGS_LINE)) >$(call shell_quote,$@)

-include $(OBJECTS:.o=.d)
