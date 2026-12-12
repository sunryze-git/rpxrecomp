# Builds the host program, $(HOST)/cafe, that runs recompiled programs: cafe <bundle directory or
# .so>. Run by each bundle's Makefile (recomp.mk), or alone: make -f recomp/runtime/host.mk
# With a MinGW CXX it builds $(HOST)/cafe.exe for Windows, the SDL window without the Qt interface.
CXX ?= c++
RUNTIME ?= $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
RUNTIME := $(RUNTIME)
HOST ?= $(abspath $(RUNTIME)/../build/recomp/host)
RUNTIME_PACKAGES := sdl3 vulkan shaderc zlib libssl libcrypto libavcodec libavutil
WINDOWS := $(findstring mingw,$(shell $(CXX) -dumpmachine))

CXXFLAGS := -O2 -g -std=c++20 -Wall -fno-strict-aliasing -I$(RUNTIME) $(shell pkg-config --cflags $(RUNTIME_PACKAGES))

RUNTIME_SOURCES := $(filter-out $(RUNTIME)/gx2_shader_reflect.cpp,$(wildcard $(RUNTIME)/*.cpp))
ifdef WINDOWS
# Sockets and TLS stay offline (net_win32.cpp) until they use Winsock.
RUNTIME_SOURCES := $(filter-out $(RUNTIME)/ios_socket.cpp $(RUNTIME)/ios_nssl.cpp,$(RUNTIME_SOURCES))
CXXFLAGS += -D_USE_MATH_DEFINES -D_POSIX_THREAD_SAFE_FUNCTIONS
endif
OBJECTS := $(patsubst $(RUNTIME)/%.cpp,$(HOST)/%.o,$(RUNTIME_SOURCES))

.SECONDARY:

.PHONY: host
ifdef WINDOWS
host: $(HOST)/cafe.exe

# Bundles are DLLs, which resolve the runtime's symbols when they are linked: against the import
# library of everything cafe.exe exports. binmode.o opens files in binary mode by default.
$(HOST)/cafe.exe $(HOST)/libcafe.dll.a &: $(OBJECTS)
	$(CXX) -o $(HOST)/cafe.exe $(OBJECTS) $(shell $(CXX) -print-file-name=binmode.o) $(LDFLAGS) \
	    -static-libgcc -static-libstdc++ -Wl,--export-all-symbols -Wl,--out-implib,$(HOST)/libcafe.dll.a \
	    $(filter-out -mwindows,$(shell pkg-config --libs $(RUNTIME_PACKAGES))) -lpthread
else
# Qt generates and links the QML resources into the same executable as the runtime.
UI := $(abspath $(RUNTIME)/../ui)
UI_BUILD := $(abspath $(HOST))/qt
$(HOST)/gx2_vk_host.o: CPPFLAGS += -DCAFE_WITH_QT

host: $(OBJECTS)
	@cmake -S $(UI) -B $(UI_BUILD) -G Ninja -DCMAKE_BUILD_TYPE=Release \
	    -DCAFE_OBJECTS="$(abspath $(OBJECTS))" -DCAFE_PACKAGES="$(RUNTIME_PACKAGES)"
	@cmake --build $(UI_BUILD) $(if $(JOBS),--parallel $(JOBS))
endif

$(HOST)/%.o: $(RUNTIME)/%.cpp $(RUNTIME)/host.mk
	@mkdir -p $(HOST)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

GX2_EMITTER_SOURCES := $(sort $(wildcard $(RUNTIME)/gx2_shader*.cpp $(RUNTIME)/gx2_shader*.h))
$(HOST)/gx2_vk_prewarm.o: $(GX2_EMITTER_SOURCES)
$(HOST)/gx2_vk_prewarm.o: CPPFLAGS += -DGX2_EMITTER_ID='"$(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'

-include $(OBJECTS:.o=.d)
