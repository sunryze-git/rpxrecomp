# Builds the host program, $(HOST)/cafe, that runs recompiled programs: cafe <bundle directory or
# .so>. Run by each bundle's Makefile (recomp.mk), or alone: make -f recomp/runtime/host.mk
# With a MinGW CXX (scripts/windows.sh) it builds $(HOST)/cafe.exe for Windows.
CXX ?= c++
RUNTIME ?= $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
RUNTIME := $(RUNTIME)
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
RUNTIME_PACKAGES := sdl3 vulkan shaderc zlib libssl libcrypto libavcodec libavutil
WINDOWS := $(findstring mingw,$(shell $(CXX) -dumpmachine))

CXXFLAGS := -O2 -g -std=c++20 -Wall -fno-strict-aliasing -I$(RUNTIME) $(shell pkg-config --cflags $(RUNTIME_PACKAGES))

RUNTIME_SOURCES := $(filter-out $(RUNTIME)/gx2_shader_reflect.cpp,$(wildcard $(RUNTIME)/*.cpp))
ifdef WINDOWS
# format(printf) means msvcrt's printf to MinGW's GCC, but libstdc++ selects MinGW's C99 one, which
# takes %zu and %lld; Linux builds check the formats.
CXXFLAGS += -D_USE_MATH_DEFINES -D_POSIX_THREAD_SAFE_FUNCTIONS -Wno-format
else
# The vendored GamePad encoder (see drh/README.md) is Linux only.
RUNTIME_SOURCES += $(shell find $(RUNTIME)/drh -name '*.cpp')
endif
OBJECTS := $(patsubst $(RUNTIME)/%.cpp,$(HOST)/%.o,$(RUNTIME_SOURCES))

.SECONDARY:

.PHONY: host
# Qt generates and links the QML resources into the same executable as the runtime.
UI := $(abspath $(RUNTIME)/../ui)
UI_BUILD := $(abspath $(HOST))/qt
$(HOST)/gx2_vk_host.o: CPPFLAGS += -DCAFE_WITH_QT

host: $(OBJECTS)
	@cmake -S $(UI) -B $(UI_BUILD) -G Ninja -DCMAKE_BUILD_TYPE=Release \
	    -DCAFE_OBJECTS="$(abspath $(OBJECTS))" -DCAFE_PACKAGES="$(RUNTIME_PACKAGES)"
	@cmake --build $(UI_BUILD) $(if $(JOBS),--parallel $(JOBS))

# The privileged GamePad radio helper, started through pkexec (tools/drh-radio).
ifndef WINDOWS
DRH_RADIO := $(abspath $(RUNTIME)/../tools/drh-radio)
host: $(HOST)/cafe-drh-radio
$(HOST)/cafe-drh-radio: $(wildcard $(DRH_RADIO)/*.cpp $(DRH_RADIO)/*.h)
	@mkdir -p $(HOST)
	$(CXX) -O2 -g -std=c++20 -Wall -o $@ $(DRH_RADIO)/main.cpp
endif

$(HOST)/%.o: $(RUNTIME)/%.cpp $(RUNTIME)/host.mk
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

GX2_EMITTER_SOURCES := $(sort $(wildcard $(RUNTIME)/gx2_shader*.cpp $(RUNTIME)/gx2_shader*.h))
$(HOST)/gx2_vk_prewarm.o: $(GX2_EMITTER_SOURCES)
$(HOST)/gx2_vk_prewarm.o: CPPFLAGS += -DGX2_EMITTER_ID='"$(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

-include $(OBJECTS:.o=.d)
