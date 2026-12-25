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

ifeq ($(origin MARCH),undefined)
MARCH :=
ifeq ($(findstring aarch64,$(TARGET_MACHINE))$(WINDOWS),aarch64)
LSE_PROBE := $(shell p=$$(mktemp) && printf '#include <sys/auxv.h>\nint main(void){return !(getauxval(AT_HWCAP) & (1ul << 8));}\n' | \
	$(CXX) -x c++ -o $$p - 2>/dev/null && $$p 2>/dev/null && echo y; rm -f $$p)
MARCH := $(if $(LSE_PROBE),-march=armv8-a+lse)
endif
endif

CXXFLAGS := -O2 -g -std=c++20 -Wall -fno-strict-aliasing -I$(RUNTIME) $(shell pkg-config --cflags $(RUNTIME_PACKAGES))
CXXFLAGS += $(MARCH)

RUNTIME_SOURCES := $(wildcard $(RUNTIME)/*.cpp)
ifdef WINDOWS
# format(printf) means msvcrt's printf to MinGW's GCC, but libstdc++ selects MinGW's C99 one, which
# takes %zu and %lld; Linux builds check the formats.
CXXFLAGS += -D_USE_MATH_DEFINES -D_POSIX_THREAD_SAFE_FUNCTIONS -Wno-format
endif
OBJECTS := $(patsubst $(RUNTIME)/%.cpp,$(HOST)/%.o,$(RUNTIME_SOURCES)) $(HOST)/version.o

.SECONDARY:

.PHONY: host
# Qt generates and links the QML resources into the same executable as the runtime.
UI := $(abspath $(RUNTIME)/../ui)
UI_BUILD := $(abspath $(HOST))/qt
$(HOST)/gx2_vk_host.o: CPPFLAGS += -DCAFE_WITH_QT

host: $(OBJECTS)
	@cmake -S $(call shell_quote,$(UI)) -B $(call shell_quote,$(UI_BUILD)) -G Ninja -DCMAKE_BUILD_TYPE=Release \
	    -DCMAKE_LINKER_TYPE=$(or $(CMAKE_LINKER_TYPE),DEFAULT) \
	    -DCAFE_OBJECTS=$(call shell_quote,$(abspath $(OBJECTS))) -DCAFE_PACKAGES="$(RUNTIME_PACKAGES)"
	@cmake --build $(call shell_quote,$(UI_BUILD)) $(if $(JOBS),--parallel $(JOBS))

# The .d file names its object as $(HOST)/name.o, which make expands. ccache would shorten the real path, and make
# would then not see that a header changed. It also lets worktrees share the object.
$(HOST)/%.o: $(RUNTIME)/%.cpp $(RUNTIME)/host.mk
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
$(HOST)/version.o: $(HOST)/version.cpp
	$(CXX) $(CXXFLAGS) -c -o $(call shell_quote,$@) $(call shell_quote,$<)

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

-include $(OBJECTS:.o=.d)
