# Builds the host program, $(HOST)/cafe, that runs recompiled programs: cafe <bundle directory or
# .so>. Run by each bundle's Makefile (recomp.mk), or alone: make -f recomp/runtime/host.mk
CXX ?= c++
RUNTIME ?= $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
RUNTIME := $(RUNTIME)
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
RUNTIME_PACKAGES := sdl3 vulkan shaderc zlib libcrypto

CXXFLAGS := -O2 -g -std=c++20 -Wall -fno-strict-aliasing -I$(RUNTIME) $(shell pkg-config --cflags $(RUNTIME_PACKAGES))

RUNTIME_SOURCES := $(filter-out $(RUNTIME)/gx2_shader_reflect.cpp,$(wildcard $(RUNTIME)/*.cpp))
OBJECTS := $(patsubst $(RUNTIME)/%.cpp,$(HOST)/%.o,$(RUNTIME_SOURCES))

.SECONDARY:

# Bundles resolve the runtime functions their code calls against the program's exported symbols.
$(HOST)/cafe: $(OBJECTS) $(RUNTIME)/host.mk
	$(CXX) -rdynamic -o $@ $(OBJECTS) -lm -lpthread $(shell pkg-config --libs $(RUNTIME_PACKAGES))

$(HOST)/%.o: $(RUNTIME)/%.cpp $(RUNTIME)/host.mk
	@mkdir -p $(HOST)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

GX2_EMITTER_SOURCES := $(sort $(wildcard $(RUNTIME)/gx2_shader*.cpp $(RUNTIME)/gx2_shader*.h))
$(HOST)/gx2_vk_prewarm.o: $(GX2_EMITTER_SOURCES)
$(HOST)/gx2_vk_prewarm.o: CPPFLAGS += -DGX2_EMITTER_ID='"$(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

-include $(OBJECTS:.o=.d)
