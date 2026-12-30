# Host tests of the runtime, the UI and the tools. Run: make -C tests check
# (display_test needs SDL3 and a GPU driver, as in the recomp shell).
#
# A test program is one rule that names its objects. $(call VARIANT,sources) builds each source once for all
# the programs that link it with that variant's flags. A source is named without .cpp, from this folder or
# from the repository's root.
CXX ?= c++
.DEFAULT_GOAL := check
BUILD ?= ../build/recomp/tests
# The console's own configuration files (config/ and proc/prefs/); the ucdb test skips them if absent.
UCDB_REAL_FILES ?= ../build/dumps/console/system
export UCDB_REAL_FILES
export TSAN_OPTIONS := halt_on_error=1
DEBUG_FLAGS ?= -g1
CXXFLAGS := -O1 $(DEBUG_FLAGS) -std=c++20 -Wall -I../runtime -I../platform
TARGET_MACHINE := $(shell $(CXX) -dumpmachine)
# Evaluated only where used: not every machine that runs some tests has every package.
pkg-cflags = $(shell pkg-config --cflags $(1))
pkg-libs = $(shell pkg-config --libs $(1))
LIBS = -lpthread -ldl
ifneq ($(findstring linux,$(TARGET_MACHINE)),)
ifneq ($(shell command -v mold),)
$(BUILD)/%_test $(BUILD)/%_test_tsan: private LIBS += -fuse-ld=mold
endif
endif

CHECKS := vulkan ui latte units fsa-races threads contexts sched-races switch-races shader-files rpx-source \
    import-trace input fs h264 ndm offline platform package ppc-diff ppc-interpreter ppc-helpers hash surface \
    host-workers shot-diff render-gate compare-vtx clean-stale spike bench guard-tool behavior skip-host \
    host-header setup compile shell changed-select windows asan microbench
check: $(CHECKS:%=check-%)
.PHONY: check $(CHECKS:%=check-%) check-vulkan-plan check-vulkan-raster check-vulkan-replay \
    check-vulkan-zero-alloc check-vulkan-upload check-vulkan-hle check-draw-lookups check-vulkan-resources \
    check-microbench-gpu check-mods check-modstore check-modcatalog check-console-cli check-latte-menu \
    check-conformance bench-cpu bench-sched bench-gpu bench-vk-native

# What each variant of the objects adds to CXXFLAGS.
SECTIONS := -ffunction-sections -fdata-sections
ASAN := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
QT_MODULES := Qt6Gui Qt6Qml Qt6Quick Qt6QuickControls2 Qt6Network Qt6QuickTest Qt6Test
obj.flags := $(SECTIONS)
o2.flags := -O2 $(SECTIONS)
pic.flags := -O2 -fPIC $(SECTIONS)
tsan.flags := -fsanitize=thread
asan.flags := $(ASAN)
vk.flags = $(call pkg-cflags,sdl3 vulkan shaderc libcrypto)
qtcore.flags = $(call pkg-cflags,Qt6Core Qt6Network)
qt.flags = -fPIC -I../ui -I$(BUILD) $(call pkg-cflags,$(QT_MODULES) vulkan sdl3)
# Optimized as host.mk does, for the benchmarks.
opt.flags := -O2 -fno-strict-aliasing -ffp-contract=off -I.
opt-vk.flags = $(opt.flags) $(vk.flags)
# Guest arithmetic in C++, as host.mk compiles it. The reference changes rounding modes too.
guest.flags := -O2 -ffp-contract=off -fno-math-errno -frounding-math -I.

vpath %.cpp ..
# $(call compile,variant). FLAGS holds what one object needs on top.
define compile
@mkdir -p $(@D)
$(CXX) $(CXXFLAGS) $($(1).flags) $(FLAGS) -MMD -MP -c $< -o $@
endef
define variant
$(1) = $$(1:%=$(BUILD)/$(1)/%.o)
$(BUILD)/$(1)/%.o: %.cpp Makefile
	$$(call compile,$(1))
$(BUILD)/$(1)/%.o: $(BUILD)/%.cpp Makefile
	$$(call compile,$(1))
endef
$(foreach name,obj o2 pic tsan asan vk qtcore qt opt opt-vk guest,$(eval $(call variant,$(name))))
-include $(wildcard $(BUILD)/*.d $(BUILD)/*/*.d $(BUILD)/*/*/*.d)

LINK = $(CXX) $(CXXFLAGS) -o $@ $(filter %.o,$^) $(LIBS)
$(BUILD)/%_test:
	$(LINK)
$(BUILD)/%_test_tsan:
	$(LINK) -fsanitize=thread
$(BUILD)/%_test_asan:
	$(LINK) $(ASAN)

# A recipe line for each program of $(1).
define newline


endef
run = $(foreach program,$(1),$(program)$(newline))

# Runtime units.

PLATFORM := runtime/platform_posix
MODS := runtime/mods $(PLATFORM)
IOS := runtime/ios runtime/ios_fsa runtime/nand $(PLATFORM)
# These include runtime sources, and drop the functions that would need the rest of the runtime.
$(addprefix $(BUILD)/,process_test threads_test contexts_test sched_race_test switch_race_test bsp_test \
    input_test coreinit_test audio_test ndm_test): private LIBS += -Wl,--gc-sections

UNIT_TESTS := $(addprefix $(BUILD)/,nand_test mods_test ios_test ios_test_tsan iosu_test crypto_test net_test \
    kernel_test audio_test isolation_test title_rules_test ucdb_test bsp_test logs_test clock_test crash_test \
    geometry_test gamepad_test coreinit_test process_test)
check-units: $(UNIT_TESTS)
	$(call run,$^)
	$(BUILD)/net_test offline
	$(BUILD)/net_test default
	$(BUILD)/net_test policy

$(BUILD)/nand_test: $(call obj,nand_test runtime/nand $(PLATFORM))

check-mods: $(BUILD)/mods_test ; $<
$(BUILD)/mods_test: $(call obj,mods_test $(MODS)) $(BUILD)/test_mod_plugin.so
$(BUILD)/test_mod_plugin.so: mods_test.cpp Makefile
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -Wall -Wno-attributes -I../runtime -x c -DTEST_MOD_PLUGIN -fPIC -shared -MMD -MP -o $@ $<

$(BUILD)/ios_test: $(call obj,ios_test runtime/ios_nodev $(IOS))
$(BUILD)/ios_test_tsan: $(call tsan,ios_test runtime/ios_nodev $(IOS))

$(BUILD)/iosu_test: $(call obj,iosu_test runtime/rpx_source $(PLATFORM))
$(BUILD)/iosu_test: private LIBS += -lcrypto -lz

$(BUILD)/crypto_test: $(call obj,crypto_test runtime/ios_crypto)
$(call obj,crypto_test runtime/ios_crypto): private FLAGS = $(call pkg-cflags,libcrypto)
$(BUILD)/crypto_test: private LIBS += $(call pkg-libs,libcrypto)

NET := net_test runtime/ios_socket runtime/ios_nssl runtime/ios_ncl
$(BUILD)/net_test: $(call obj,$(NET) runtime/ios runtime/nand runtime/ucdb $(PLATFORM))
$(call obj,$(NET)): private FLAGS = $(call pkg-cflags,libssl libcrypto)
$(BUILD)/net_test: private LIBS += $(call pkg-libs,libssl libcrypto)

$(BUILD)/kernel_test: $(call obj,kernel_test runtime/kernel)

$(BUILD)/audio_test: $(call obj,audio_test)
$(call obj,audio_test): private FLAGS = $(call pkg-cflags,sdl3)
$(BUILD)/audio_test: private LIBS += $(call pkg-libs,sdl3)

$(BUILD)/isolation_test: $(call obj,isolation_test runtime/isolation $(PLATFORM))

$(BUILD)/title_rules_test: $(call obj,title_rules_test runtime/title_rules runtime/isolation runtime/rpx_source \
    runtime/logs $(PLATFORM))
$(BUILD)/title_rules_test: private LIBS += -lcrypto -lz

$(BUILD)/ucdb_test: $(call obj,ucdb_test runtime/ucdb $(PLATFORM))
$(BUILD)/bsp_test: $(call obj,bsp_test)
$(BUILD)/logs_test: $(call obj,logs_test runtime/logs $(PLATFORM))
$(BUILD)/clock_test: $(call obj,clock_test)
$(BUILD)/crash_test: $(call obj,crash_test runtime/crash $(PLATFORM))

$(BUILD)/geometry_test: $(call obj,geometry_test)
$(call obj,geometry_test gamepad_test): private FLAGS = $(call pkg-cflags,sdl3)
$(BUILD)/gamepad_test: $(call obj,gamepad_test)
$(BUILD)/gamepad_test: private LIBS += $(call pkg-libs,sdl3)

$(BUILD)/coreinit_test: $(call obj,coreinit_test)

$(BUILD)/process_test: $(call obj,process_test runtime/swkbd runtime/ppc_interpreter runtime/nand \
    runtime/rpx_source $(MODS))
$(BUILD)/process_test: private LIBS += -lcrypto -lz

check-fsa-races: $(BUILD)/fsa_race_test ; $<
$(BUILD)/fsa_race_test: $(call obj,fsa_race_test $(IOS))

check-threads: $(BUILD)/threads_test ; $<
$(BUILD)/threads_test: $(call obj,threads_test runtime/crash $(PLATFORM)) $(BUILD)/fault_bundle.so
$(BUILD)/threads_test: private LIBS += -L$(BUILD) -l:fault_bundle.so -Wl,-rpath,'$$ORIGIN'
$(BUILD)/fault_bundle.so: fault_bundle.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -I../runtime -MMD -MP -o $@ $<

check-contexts: $(BUILD)/contexts_test ; $<
$(BUILD)/contexts_test: $(call pic,contexts_test $(PLATFORM))

check-sched-races: $(BUILD)/sched_race_test ; $<
$(BUILD)/sched_race_test: $(call o2,sched_race_test $(PLATFORM))

check-switch-races: $(BUILD)/switch_race_test ; $<
$(BUILD)/switch_race_test: $(call o2,switch_race_test $(PLATFORM))

check-shader-files: $(BUILD)/shader_files_test ; $<
$(BUILD)/shader_files_test: $(call asan,shader_files_test runtime/shader_files)
$(BUILD)/shader_files_test: private LIBS += $(ASAN)

check-rpx-source: $(BUILD)/rpx_source_test ; $<
$(BUILD)/rpx_source_test: $(call obj,rpx_source_test runtime/rpx_source)
$(BUILD)/rpx_source_test: private LIBS += -lcrypto -lz

check-import-trace: $(BUILD)/import_trace_test ; $<
$(BUILD)/import_trace_test: $(call obj,import_trace_test)
$(BUILD)/import_trace_test: private LIBS += -lz

check-input: $(BUILD)/input_test ; $<
$(BUILD)/input_test: $(call obj,input_test runtime/ucdb $(PLATFORM))

check-fs: $(BUILD)/fs_test ; $<
$(BUILD)/fs_test: $(call obj,fs_test runtime/fs runtime/services runtime/nand runtime/ucdb $(PLATFORM))

check-h264: $(BUILD)/h264_test ; $<
$(BUILD)/h264_test: $(call obj,h264_test runtime/h264)
$(call obj,h264_test runtime/h264): private FLAGS = $(call pkg-cflags,libavcodec libavutil)
$(BUILD)/h264_test: private LIBS += $(call pkg-libs,libavcodec libavutil)

check-ndm: $(BUILD)/ndm_test ; $<
$(BUILD)/ndm_test: $(call obj,ndm_test)

check-offline: $(BUILD)/offline_test ; $<
$(BUILD)/offline_test: $(call obj,offline_test runtime/ios_startup runtime/ucdb runtime/nand $(PLATFORM))

check-platform: $(BUILD)/platform_test ; $<
$(BUILD)/platform_test: $(call obj,platform_test $(PLATFORM))
# platform_test.exe builds with a MinGW CXX (scripts/windows.sh) and runs under Wine.
$(BUILD)/platform_test.exe: platform_test.cpp check.h ../runtime/platform_win32.cpp ../runtime/platform.h \
    ../runtime/net_host.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ platform_test.cpp ../runtime/platform_win32.cpp -lws2_32 -lpthread

check-package: $(BUILD)/package_test ; $<
$(BUILD)/package_test: $(call obj,package_test)

check-compile: $(BUILD)/bundle_status_test
	$<
	python3 compile_test.py
$(BUILD)/bundle_status_test: $(call obj,bundle_status_test)

# GPU units that need no device.

check-latte: $(addprefix $(BUILD)/,latte_capture_test latte_tcl_test latte_tcl_poll_test latte_test)
	$(BUILD)/latte_capture_test
	$(BUILD)/latte_tcl_test
	RECOMP_LATTE_RENDER=0 $(BUILD)/latte_tcl_test
	$(BUILD)/latte_tcl_poll_test
	$(BUILD)/latte_test
	RECOMP_WRITE_TRACKER=async $(BUILD)/latte_test

TCL := runtime/latte_cp runtime/latte_capture runtime/avm $(MODS)
poll.flags := -DLATTE_TCL_ALWAYS_POLL=true
$(eval $(call variant,poll))
$(BUILD)/latte_capture_test: $(call obj,latte_capture_test runtime/latte_capture runtime/latte_cp $(PLATFORM))
$(BUILD)/latte_tcl_test: $(call obj,latte_tcl_test $(TCL))
$(BUILD)/latte_tcl_poll_test: $(call poll,latte_tcl_test) $(call obj,$(TCL))
$(call obj,latte_tcl_test) $(call poll,latte_tcl_test): private FLAGS := -DLATTE_TCL_MAX_DEFERRAL_US=100000
$(BUILD)/latte_test: $(call obj,latte_test runtime/latte_cp)

check-hash: $(addprefix $(BUILD)/,hash_test gx2_page_table_test)
	$(call run,$^)
$(BUILD)/hash_test: $(call obj,hash_test)
$(BUILD)/gx2_page_table_test: $(call obj,gx2_page_table_test)

check-surface: $(addprefix $(BUILD)/,surface_test surface_test_tsan gx2_renderer_test render_lock_test \
    render_lock_test_tsan)
	$(BUILD)/gx2_renderer_test
	$(BUILD)/render_lock_test
	$(BUILD)/render_lock_test_tsan
	RECOMP_HOST_WORKERS=0 $(BUILD)/surface_test > $(BUILD)/surface_serial.txt
	RECOMP_HOST_WORKERS=4 $(BUILD)/surface_test > $(BUILD)/surface_workers.txt
	cmp $(BUILD)/surface_serial.txt $(BUILD)/surface_workers.txt
	RECOMP_HOST_WORKERS=4 $(BUILD)/surface_test_tsan > /dev/null

SURFACE := surface_test runtime/gx2_surface
$(BUILD)/surface_test: $(call obj,$(SURFACE))
$(BUILD)/surface_test_tsan: $(call tsan,$(SURFACE))
$(BUILD)/gx2_renderer_test: $(call obj,gx2_renderer_test runtime/gx2 runtime/gx2_surface)
$(call obj,gx2_renderer_test runtime/gx2): private FLAGS = $(call pkg-cflags,sdl3 vulkan)
$(BUILD)/render_lock_test: $(call obj,render_lock_test)
$(BUILD)/render_lock_test_tsan: $(call tsan,render_lock_test)

check-host-workers: $(addprefix $(BUILD)/,host_workers_test host_workers_test_tsan)
	$(call run,$^)
$(BUILD)/host_workers_test: $(call obj,host_workers_test)
$(BUILD)/host_workers_test_tsan: $(call tsan,host_workers_test)

check-asan: check-shader-files $(addprefix $(BUILD)/,mods_test_asan gx2_page_table_test_asan surface_test_asan \
    latte_test_asan)
	$(BUILD)/mods_test_asan
	$(BUILD)/gx2_page_table_test_asan
	RECOMP_HOST_WORKERS=0 $(BUILD)/surface_test_asan > /dev/null
	$(BUILD)/latte_test_asan
$(BUILD)/mods_test_asan: $(call asan,mods_test $(MODS)) $(BUILD)/test_mod_plugin.so
$(BUILD)/gx2_page_table_test_asan: $(call asan,gx2_page_table_test)
$(BUILD)/surface_test_asan: $(call asan,$(SURFACE))
$(BUILD)/latte_test_asan: $(call asan,latte_test runtime/latte_cp)

# Vulkan.

# A CPU readback inside a GPU-only scope fails the Vulkan checks. strict-readback turns it off itself
# to cover the warning path. Cases with RECOMP_VK_READBACK_STRICT=0 still reach CPU fallbacks during
# draws: format reinterpretation in sample_fast, and coverage reconciliation or target replacement in
# color_fast.
check-vulkan check-vulkan-plan check-vulkan-raster check-vulkan-replay check-vulkan-zero-alloc check-vulkan-upload \
    check-vulkan-hle check-draw-lookups check-vulkan-resources: override export RECOMP_VK_READBACK_STRICT := 1
check-vulkan-replay check-vulkan-zero-alloc check-vulkan-upload check-vulkan-hle check-draw-lookups \
    check-vulkan-resources: private export RECOMP_VK_VALIDATION := 1

check-vulkan: $(addprefix $(BUILD)/,gx2_vk_display_test gx2_shader_abi_test) check-vulkan-plan \
    check-vulkan-raster check-vulkan-replay check-vulkan-zero-alloc check-vulkan-upload check-vulkan-hle \
    check-draw-lookups check-vulkan-resources check-microbench-gpu
	$(BUILD)/gx2_shader_abi_test
	python3 gx2_vk_gate.py $(BUILD)/gx2_vk_display_test
	python3 gx2_vk_validation_test.py $(BUILD)/gx2_vk_display_test $(BUILD)/gx2_vk_raster_test

check-vulkan-plan: $(BUILD)/gx2_vk_plan_test ; $<
check-vulkan-replay: $(BUILD)/latte_replay_test ; $<
check-vulkan-zero-alloc: $(BUILD)/gx2_zero_alloc_test ; $<
check-vulkan-upload: $(BUILD)/gx2_vk_upload_test ; $<
check-vulkan-hle: $(BUILD)/display_test
	$<
	$< stop
	$< ui
check-draw-lookups: $(BUILD)/gx2_vk_raster_test ; $< draw-address-lookups
check-vulkan-resources: $(BUILD)/gx2_vk_raster_test
	$< hardware-profile
	$< depth-clear-faults
	$< depth-clear-baseline
	$< depth-clear-baseline-overlap
	$< depth-clear-submission-order
	$< depth-copy-shared-page
	$< geometry-rewrites
	$< geometry-tracking
	RECOMP_WRITE_TRACKER=async $< geometry-tracking
	$< geometry-key-hash
	$< depth-allocation-failure

# Each case is a process of its own, so several run at a time. Lower VULKAN_JOBS on a small GPU.
VULKAN_JOBS ?= 4
check-vulkan-raster: private export VULKAN_RASTER_CASES = $(RASTER_CASES)$(RASTER_CASES_LINUX)
check-vulkan-raster: $(BUILD)/gx2_vk_raster_test
	python3 run_cases.py $(VULKAN_JOBS) VULKAN_RASTER_CASES
define RASTER_CASES
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $<
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_DISABLE_OPTIONAL=1 $<
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_LATTE_RENDER_SCALE=2 $<
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 $< cpu-target-rebind
	RECOMP_VK_VALIDATION=1 $< render-scale
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 $< render-scale
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=0.5 $< render-scale
	RECOMP_VK_VALIDATION=1 $< anisotropy
	RECOMP_VK_VALIDATION=1 $< wireframe
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_WIREFRAME=1 $< wireframe
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_WIREFRAME=0 $< wireframe
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=fillModeNonSolid $< wireframe
	RECOMP_VK_VALIDATION=1 $< draw-mask
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_MASK_DRAWS=0-1 $< draw-mask
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_MASK_DRAWS=2 $< draw-mask
	RECOMP_VK_VALIDATION=1 $< scaled-depth
	RECOMP_VK_VALIDATION=1 $< fetch-formats
	RECOMP_VK_VALIDATION=1 $< dirty-draw
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_EDS3=1 $< dirty-draw
	RECOMP_VK_VALIDATION=1 $< long-draw-batch
	RECOMP_VK_VALIDATION=1 $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=0 $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=0 RECOMP_VK_HIDE=largeBindlessHeap $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=1 RECOMP_VK_HIDE=largeBindlessHeap $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=0 RECOMP_VK_HIDE=graphicsPushConstants $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=1 $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=1 RECOMP_VK_PUSH_REGISTERS=0 $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=1 RECOMP_VK_HIDE=VK_KHR_push_descriptor $< fragment-texture-slots
	RECOMP_VK_VALIDATION=1 $< blend-switch
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_EDS3=1 $< blend-switch
	RECOMP_VK_VALIDATION=1 $< initial-color-clear
	RECOMP_VK_VALIDATION=1 $< tbdr-render-passes
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 $< tbdr-render-passes
	RECOMP_VK_VALIDATION=1 $< tbdr-extended
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< tbdr-extended
	RECOMP_VK_VALIDATION=1 $< inline-uniform-blocks
	RECOMP_VK_VALIDATION=1 $< cube-address-fold
	RECOMP_VK_VALIDATION=1 $< raster-registers
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_REGISTERS=0 $< raster-registers
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=VK_KHR_push_descriptor $< raster-registers
	RECOMP_VK_VALIDATION=1 $< draw-reuse
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_REGISTERS=0 $< draw-reuse
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=0 RECOMP_VK_HIDE=largeBindlessHeap $< draw-reuse
	RECOMP_VK_VALIDATION=1 RECOMP_VK_PUSH_DESCRIPTORS=1 $< draw-reuse
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< draw-reuse
	RECOMP_VK_VALIDATION=1 $< signed-viewport
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_HIDE=depthClipEnable $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_DISABLE_EDS3=1 $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_DISABLE_EDS3=1 RECOMP_VK_HIDE=depthClipEnable $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_HIDE=depthClamp $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_HIDE=shaderClipDistance $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_SHADER_EMITTER=shaderc $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_SHADER_EMITTER=shaderc RECOMP_VK_HIDE=shaderClipDistance,depthClamp $< clip-control
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 RECOMP_VK_DISABLE_OPTIONAL=1 $< clip-control
	RECOMP_VK_VALIDATION=1 $< shadow-lod-ops
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=direct $< shadow-lod-ops
	RECOMP_VK_VALIDATION=1 $< hardware-measurements
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< hardware-measurements
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=VK_KHR_push_descriptor $< hardware-measurements
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=shaderFloatControls2 $< hardware-measurements
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_EXACT_MULADD=1 $< exact-muladd
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_EXACT_MULADD=1 RECOMP_SHADER_EMITTER=shaderc $< exact-muladd
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 $< depth-readback
	RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 $< occlusion-event
	RECOMP_VK_VALIDATION=1 $< sync-icon
	RECOMP_VK_VALIDATION=1 $< async
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< async-full
	RECOMP_VK_VALIDATION=1 $< surface-cache
	RECOMP_VK_VALIDATION=1 $< bucket-cache
	RECOMP_VK_VALIDATION=1 $< srgb-resolve
	RECOMP_VK_VALIDATION=1 $< srgb-scan
	RECOMP_VK_VALIDATION=1 $< degamma-srgb
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< cpu-target-write
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< cpu-target-same-value
	RECOMP_VK_VALIDATION=1 $< cpu-restored-byte
	RECOMP_VK_VALIDATION=1 $< cpu-target-rebind
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< offset-target-pending
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< offset-target-resident
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< offset-target-readback
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< offset-target-latest
	RECOMP_VK_VALIDATION=1 $< offset-target-reverse
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< offset-target-alternating
	RECOMP_VK_VALIDATION=1 $< target-format-alias
	RECOMP_VK_VALIDATION=1 $< shared-page-layers
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< shared-page-layers
	RECOMP_VK_VALIDATION=1 $< unannounced-cpu-write
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< subpage-cpu-write
	RECOMP_VK_VALIDATION=1 $< shared-page-cpu-write
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< adjacent-target-store
	RECOMP_VK_VALIDATION=1 $< store-races-cpu-writes
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< store-races-cpu-writes
	RECOMP_VK_VALIDATION=1 $< shrunk-target-coverage
	RECOMP_VK_VALIDATION=1 $< foreground-free-area-discard
	RECOMP_VK_VALIDATION=1 $< release-exited-process
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< global-uniform-sync
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< guest-thread-invalidate
	RECOMP_VK_VALIDATION=1 $< bounded-target-hash
	RECOMP_VK_VALIDATION=1 $< coalesced-target-scan
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< coalesced-target-scan
	RECOMP_VK_VALIDATION=1 $< replaced-target-mips
	RECOMP_VK_VALIDATION=1 $< remapped-target-mips
	RECOMP_VK_VALIDATION=1 $< retained-target-pages
	RECOMP_VK_VALIDATION=1 $< render-to-mip
	RECOMP_VK_VALIDATION=1 $< cube-mips
	RECOMP_VK_VALIDATION=1 $< binding-reuse
	RECOMP_VK_VALIDATION=1 $< cube-map-reuse
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< cube-map-reuse
	RECOMP_VK_VALIDATION=1 $< cube-redraw
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< cube-redraw
	RECOMP_VK_VALIDATION=1 $< cube-array
	RECOMP_VK_VALIDATION=1 $< cube-view-types
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< cube-view-types
	RECOMP_VK_VALIDATION=1 $< alpha-compare
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< cube-array
	RECOMP_VK_VALIDATION=1 $< array-slice-2d-view
	RECOMP_VK_VALIDATION=1 $< depth-clear-layers
	RECOMP_VK_VALIDATION=1 $< depth-array-views
	RECOMP_VK_VALIDATION=1 $< color-array-views
	RECOMP_VK_VALIDATION=1 $< sparse-color-exports
	RECOMP_VK_VALIDATION=1 $< polygon-offset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< polygon-offset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=depthBiasControl $< polygon-offset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=floatRepresentation $< polygon-offset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=floatRepresentation,VK_FORMAT_D24_UNORM_S8_UINT $< polygon-offset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=depthBiasControl $< depth-array-views
	RECOMP_VK_VALIDATION=1 $< masked-target-store
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< cpu-overlap-write
	RECOMP_VK_VALIDATION=1 $< cpu-color-read
	env -u RECOMP_VK_GPU_DETILE RECOMP_VK_VALIDATION=1 $< tiled-texture-upload
	RECOMP_VK_VALIDATION=1 RECOMP_VK_GPU_DETILE=1 $< tiled-texture-upload
	RECOMP_VK_VALIDATION=1 RECOMP_VK_GPU_DETILE=0 $< tiled-texture-upload
	RECOMP_VK_VALIDATION=1 $< dirty-texture-levels
	RECOMP_VK_VALIDATION=1 RECOMP_VK_GPU_DETILE=0 $< dirty-texture-levels
	RECOMP_VK_VALIDATION=1 RECOMP_VK_GPU_DETILE=1 $< dirty-texture-levels
	RECOMP_VK_VALIDATION=1 $< device-capabilities
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< device-capabilities
	RECOMP_VK_VALIDATION=1 RECOMP_VK_HIDE=shaderClipDistance $< device-capabilities
	RECOMP_VK_VALIDATION=1 $< tiling-parity
	RECOMP_VK_VALIDATION=1 $< texel-pipe-parity
	RECOMP_VK_VALIDATION=1 $< depth-transcode
	RECOMP_VK_VALIDATION=1 $< strict-readback
	RECOMP_VK_VALIDATION=1 $< color-resolve
	RECOMP_VK_VALIDATION=1 $< depth-readback
	RECOMP_VK_VALIDATION=1 $< msaa-depth-readback
	RECOMP_VK_VALIDATION=1 $< depth-clear-words
	RECOMP_VK_VALIDATION=1 $< layered-depth-reconcile-clear
	RECOMP_VK_VALIDATION=1 $< db-clear-discards-reload
	RECOMP_VK_VALIDATION=1 RECOMP_VK_GPU_DETILE=1 $< by-level-mip-uploads
	RECOMP_VK_VALIDATION=1 $< foreground-depth-words
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< depth-clear-replaced-target
	RECOMP_VK_VALIDATION=1 $< foreground-surfaces
	RECOMP_VK_VALIDATION=1 $< foreground-msaa
	RECOMP_VK_VALIDATION=1 $< foreground-msaa-raw-depth
	RECOMP_VK_VALIDATION=1 $< osscreen
	RECOMP_VK_VALIDATION=1 $< cpu-scan-after-draw
	RECOMP_VK_VALIDATION=1 $< cpu-scan-reuse
	RECOMP_VK_VALIDATION=1 $< tracked-page-ranges
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< tracked-page-ranges
	RECOMP_VK_VALIDATION=1 $< tracked-arena
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< tracked-arena
	RECOMP_VK_VALIDATION=1 $< ordered-texture-watches
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< ordered-texture-watches
	RECOMP_VK_VALIDATION=1 $< lazy-uniform-invalidation
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< lazy-uniform-invalidation
	RECOMP_VK_VALIDATION=1 $< hot-page-disarmament
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< hot-page-disarmament
	RECOMP_VK_VALIDATION=1 $< staged-guest-read
	RECOMP_VK_VALIDATION=1 $< tiered-sync-uffd
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< tiered-sync-uffd
	RECOMP_VK_VALIDATION=1 $< stream-capture
	RECOMP_VK_VALIDATION=1 $< async-stream-capture
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=1 $< stream-out-gpu-resident
	RECOMP_VK_VALIDATION=1 $< stream-statistics
	RECOMP_VK_VALIDATION=1 $< geometry-rings
	RECOMP_VK_VALIDATION=1 $< geometry-high-ring
endef
ifeq ($(shell uname -s),Linux)
define RASTER_CASES_LINUX

	RECOMP_VK_VALIDATION=1 $< small-target-tiling
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< shader-failure
	RECOMP_VK_VALIDATION=1 $< pipeline-libraries
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< pipeline-libraries
	RECOMP_VK_VALIDATION=1 RECOMP_VK_TEST_SMALL_CACHE=1 $< program-retention
	python3 gx2_vk_prewarm_test.py $<
	RECOMP_VK_VALIDATION=1 RECOMP_SHADER_EMITTER=shaderc $< async-shader-failure
	RECOMP_VK_VALIDATION=1 $< discarded-recording
	RECOMP_VK_VALIDATION=1 $< discarded-ownership
	RECOMP_VK_VALIDATION=1 $< discarded-face-redraw
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< discarded-face-redraw
	RECOMP_VK_VALIDATION=1 $< interrupted-flush
	RECOMP_VK_VALIDATION=1 $< ordered-crops
	RECOMP_VK_VALIDATION=1 $< completion-event
	RECOMP_VK_VALIDATION=1 $< foreground-completion
	RECOMP_VK_VALIDATION=1 $< occlusion-event
	RECOMP_VK_VALIDATION=1 $< async-occlusion
	RECOMP_VK_VALIDATION=1 $< occlusion-reset
	RECOMP_VK_VALIDATION=1 RECOMP_VK_DISABLE_OPTIONAL=1 $< occlusion-unavailable
	RECOMP_VK_VALIDATION=1 $< pending-shutdown
	RECOMP_VK_VALIDATION=1 $< pending-shutdown-write
	RECOMP_VK_VALIDATION=1 $< shutdown-owner
	RECOMP_VK_VALIDATION=1 $< shutdown-tracked-watches
endef
endif

# The renderer. What of it needs no graphics headers is built as for the other tests.
RENDERER_VK := $(basename $(patsubst ../%,%,$(wildcard ../runtime/gx2_vk_*.cpp))) \
    runtime/gx2_shader runtime/gx2_shader_vk runtime/latte_render
RENDERER_PLAIN := runtime/gx2_surface runtime/latte_cp runtime/logs runtime/shader_files $(MODS)
RENDERER = $(call vk,$(RENDERER_VK)) $(call obj,$(RENDERER_PLAIN))
DEVICE := $(addprefix runtime/gx2_vk_,bindings debug device display filter recorder scale vma)
SHADERS := runtime/gx2_shader runtime/gx2_shader_vk

TEXEL_OBJDIR := $(BUILD)/vk/runtime
include ../runtime/texel-shaders.mk
TEXEL_TEST_FLAGS := $(if $(TEXEL_SPV),-DGX2_PRECOMPILED_TEXELS -I$(TEXEL_OBJDIR))
$(call vk,latte_gpu_test gx2_shader_abi_test): $(TEXEL_SPV)
$(call vk,gx2_shader_abi_test): private FLAGS = $(TEXEL_TEST_FLAGS)

GX2_EMITTER_SOURCES := $(sort $(wildcard ../runtime/gx2_shader*.cpp ../runtime/gx2_shader*.h))
GX2_EMITTER_ID = $(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
$(call vk,runtime/gx2_vk_prewarm): $(GX2_EMITTER_SOURCES)
$(call vk,runtime/gx2_vk_prewarm): private FLAGS = -DGX2_EMITTER_ID='"$(GX2_EMITTER_ID)"'

DISPLAY_FIXTURES := gx2_vk_display_test gx2_vk_bindings_test gx2_vk_scan_test
$(call vk,$(DISPLAY_FIXTURES)): private FLAGS = $(SUBMIT_FLAGS) \
    -DGX2_ABI_FIXTURES='"$(abspath fixtures/gx2_shader_abi)"'

ifeq ($(shell uname -s),Linux)
comma := ,
wraps = $(1:%=-Wl$(comma)--wrap=%)
PIPELINE_FLAGS = -DGX2_TEST_WRAP_PIPELINE $(TEXEL_TEST_FLAGS)
PIPELINE_WRAPS := $(call wraps,vkCreateGraphicsPipelines vkCreateComputePipelines vkCmdBeginRendering \
    vkCmdSetViewport vkGetPhysicalDeviceFormatProperties shaderc_compile_into_spv vmaCreateBufferWithAlignment \
    vkGetPhysicalDeviceImageFormatProperties2 vmaCreateImage vkCreateQueryPool vkDestroyQueryPool \
    vkGetQueryPoolResults vkCmdBindPipeline fsync fwrite vkCmdSetBlendConstants vkCmdSetDepthBias \
    vkCmdSetStencilReference vkCmdSetStencilCompareMask vkCmdSetStencilWriteMask vkUpdateDescriptorSets \
    vkCmdPushConstants vkCmdDispatch vkCmdClearDepthStencilImage vkCmdClearColorImage vkCmdResolveImage \
    vkCmdPipelineBarrier2 vkGetDeviceProcAddr vkCmdCopyImage)
$(call vk,latte_gpu_test): private FLAGS = $(PIPELINE_FLAGS)
SUBMIT_FLAGS := -DGX2_TEST_WRAP_SUBMIT
$(BUILD)/gx2_vk_display_test: private LIBS += $(call wraps,vkBeginCommandBuffer vkQueueSubmit2 vkGetDeviceProcAddr)
$(call vk,gx2_zero_alloc_test): private FLAGS := -DGX2_WRAP_MALLOC
$(BUILD)/gx2_zero_alloc_test: private LIBS += -Wl,--version-script=gx2_zero_alloc.map -rdynamic \
    $(call wraps,malloc free vkCmdDrawIndexed vkCmdDispatch vkUpdateDescriptorSets)
endif

VK_LIBS = $(call pkg-libs,sdl3 vulkan shaderc libcrypto zlib)
$(addprefix $(BUILD)/,gx2_vk_raster_test latte_replay_test gx2_zero_alloc_test gx2_vk_upload_test \
    gx2_vk_display_test display_test gx2_shader_abi_test): private LIBS += $(VK_LIBS)

$(BUILD)/gx2_vk_plan_test: $(call obj,gx2_vk_plan_test)
RASTER_TEST = $(call vk,latte_gpu_test latte_cache_test) $(RENDERER)
$(BUILD)/gx2_vk_raster_test: $(RASTER_TEST)
$(BUILD)/gx2_vk_raster_test: private LIBS += $(PIPELINE_WRAPS)
$(BUILD)/latte_replay_test: $(call vk,latte_replay_test runtime/latte_replay) $(call obj,runtime/latte_capture) \
    $(RENDERER)
$(BUILD)/gx2_zero_alloc_test: $(call vk,gx2_zero_alloc_test) $(RENDERER) gx2_zero_alloc.map
$(BUILD)/gx2_vk_upload_test: $(call vk,gx2_vk_upload_test runtime/gx2_vk_scan $(DEVICE) $(SHADERS)) \
    $(call obj,runtime/gx2_surface $(PLATFORM))
$(BUILD)/gx2_vk_display_test: $(call vk,$(DISPLAY_FIXTURES) runtime/gx2_vk_scan $(DEVICE) $(SHADERS)) \
    $(call obj,runtime/gx2_surface $(PLATFORM))
$(BUILD)/display_test: $(call vk,display_test runtime/gx2_vk_host $(DEVICE)) $(call obj,$(MODS))
$(BUILD)/gx2_shader_abi_test: $(call vk,gx2_shader_abi_test gx2_shader_reflect $(SHADERS))

# UI and storage.

UI_TESTS := $(addprefix $(BUILD)/,buildprogress_test preferences_test crashreport_test nandstore_test \
    consolestore_test titles_test discord_test ui_logs_test)
OFFSCREEN := QT_QPA_PLATFORM=offscreen
SOFTWARE := $(OFFSCREEN) QT_QUICK_BACKEND=software
check-ui: check-console-cli check-modstore check-modcatalog $(UI_TESTS) \
    $(addprefix $(BUILD)/,session_test window_test label_test guestview_test)
	$(call run,$(UI_TESTS))
	$(OFFSCREEN) $(BUILD)/session_test
	$(SOFTWARE) $(BUILD)/window_test $(BUILD)/qml
	$(SOFTWARE) $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=1.25 $(SOFTWARE) $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=1.5 $(SOFTWARE) $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=2 $(SOFTWARE) $(BUILD)/label_test $(BUILD)/qml
	$(SOFTWARE) $(BUILD)/guestview_test

# Qt's code generator. Its output for window_test.cpp is included by that file.
define moc
@mkdir -p $(@D)
$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I $(1)) $< -o $@
endef
$(BUILD)/moc/%.cpp: ../ui/%.h
	$(call moc,Qt6Quick)
$(BUILD)/moc/%.cpp: ../platform/%.h
	$(call moc,Qt6Core Qt6Network)
.PRECIOUS: $(BUILD)/moc/%.cpp
$(BUILD)/window_test.moc: window_test.cpp
	$(call moc,Qt6Quick)
$(call qt,window_test): $(BUILD)/window_test.moc

NANDSTORE = $(call qtcore,platform/nandstore platform/titlecatalog moc/nandstore) $(call obj,$(MODS))
MODSTORE = $(call qtcore,platform/modstore platform/cemurules moc/modstore)
SESSION = $(call qt,ui/session ui/crashreport ui/discord ui/titles moc/session moc/titles) $(NANDSTORE)

check-modstore: $(BUILD)/modstore_test ; $<
check-modcatalog: $(BUILD)/modcatalog_test ; $<
$(BUILD)/modstore_test: $(call qtcore,modstore_test) $(MODSTORE) $(NANDSTORE)
$(BUILD)/modcatalog_test: $(call qtcore,modcatalog_test platform/modcatalog moc/modcatalog) $(MODSTORE) $(NANDSTORE)
$(BUILD)/nandstore_test: $(call qtcore,nandstore_test) $(NANDSTORE)
$(BUILD)/consolestore_test: $(call qtcore,consolestore_test platform/consolestore moc/consolestore) \
    $(call obj,runtime/ucdb) $(NANDSTORE)
$(addprefix $(BUILD)/,modstore_test modcatalog_test nandstore_test consolestore_test): \
    private LIBS += $(call pkg-libs,Qt6Core Qt6Network)

check-console-cli: $(BUILD)/rpx-services
	python3 console_cli_test.py $<
$(BUILD)/rpx-services: $(call qtcore,platform/cli platform/shadercache platform/consolestore moc/shadercache \
    moc/consolestore) $(call obj,runtime/ucdb) $(MODSTORE) $(NANDSTORE)
	$(LINK)
$(BUILD)/rpx-services: private LIBS += $(call pkg-libs,Qt6Core)

$(BUILD)/buildprogress_test: $(call obj,buildprogress_test)

$(BUILD)/preferences_test: $(call qt,preferences_test ui/preferences ui/controllers moc/preferences moc/controllers)
$(BUILD)/preferences_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml vulkan sdl3)

$(BUILD)/crashreport_test: $(call qt,crashreport_test ui/crashreport)
$(BUILD)/crashreport_test: private LIBS += $(call pkg-libs,Qt6Core)

$(BUILD)/titles_test: $(call qt,titles_test ui/titles moc/titles) $(NANDSTORE)
$(BUILD)/titles_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml Qt6Quick vulkan)

$(BUILD)/discord_test: $(call qt,discord_test ui/discord)
$(BUILD)/discord_test: private LIBS += $(call pkg-libs,Qt6Network)

$(BUILD)/ui_logs_test: $(call qt,ui_logs_test ui/logs moc/logs)
$(BUILD)/ui_logs_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml)

$(BUILD)/session_test: $(call qt,session_test) $(SESSION)
$(BUILD)/session_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml Qt6Quick Qt6Network vulkan)

$(BUILD)/window_test: $(call qt,window_test ui/stores ui/preferences ui/controllers ui/logs moc/stores \
    moc/preferences moc/controllers moc/logs) $(SESSION) $(MODSTORE) \
    $(call qtcore,platform/modcatalog platform/consolestore platform/shadercache moc/modcatalog moc/consolestore \
    moc/shadercache) $(call obj,runtime/ucdb) $(BUILD)/qml/Cafe/Ui/qmldir
$(BUILD)/window_test: private LIBS += $(call pkg-libs,$(QT_MODULES) vulkan)

$(BUILD)/label_test: $(call qt,label_test ui/preferences moc/preferences) $(BUILD)/qml/Cafe/Ui/qmldir
$(BUILD)/label_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml Qt6Quick Qt6QuickControls2 Qt6Test vulkan)

$(BUILD)/guestview_test: $(call qt,guestview_test ui/guestview ui/mousecapture moc/guestview)
$(BUILD)/guestview_test: private LIBS += $(call pkg-libs,Qt6Gui Qt6Qml Qt6Quick Qt6Test vulkan)

# The window's scene as a module that loads from its source files.
$(BUILD)/qml/Cafe/Ui/qmldir: $(wildcard ../ui/*.qml)
	rm -rf $(BUILD)/qml
	mkdir -p $(@D)
	ln -s $(abspath $^) $(@D)
	{ echo "module Cafe.Ui"; for file in $(basename $(notdir $^)); do \
	    case $$file in Theme|GameOptionList) printf 'singleton ' ;; esac; echo "$$file 1.0 $$file.qml"; done; } > $@

# PowerPC.

# Guest code compiled as recomp.mk does, at the level this machine gets and at each older one that it still
# supports. One target per level, so that make -j runs them side by side.
include ../runtime/march.mk
OLDER_LEVELS := $(filter-out %+rcpc,$(wordlist 2,9,$(CPU_LEVELS)) $(if $(filter aarch64-%,$(TARGET_MACHINE)),armv8-a))
GUEST_LEVELS := default $(OLDER_LEVELS)
# $(call GUEST_MARCH,level)
GUEST_MARCH = $(if $(filter-out default,$(1)),-march=$(1))
RECOMPILER_SOURCES := ../Cargo.toml ../Cargo.lock $(wildcard ../src/*.rs ../src/*/*.rs ../src/cemu_patch/encodings.txt ../src/llvm_*.ll)
RUNTIME := $(abspath ../runtime)

# What the recompiler makes of each instruction against an interpreter written from the manual.
PPC_DIFF := $(BUILD)/ppc-diff
.PHONY: $(addprefix check-ppc-diff-,$(GUEST_LEVELS))
check-ppc-diff: $(addprefix check-ppc-diff-,$(GUEST_LEVELS))
$(addprefix check-ppc-diff-,$(GUEST_LEVELS)): check-ppc-diff-%: $(PPC_DIFF)/%/test
	$<
$(PPC_DIFF)/cases.cpp: $(RECOMPILER_SOURCES)
	mkdir -p $(PPC_DIFF)
	cargo run --quiet --locked --manifest-path ../Cargo.toml --bin ppc_diff_gen -- $@ $(PPC_DIFF)/cases.ll
$(PPC_DIFF)/%/code.o: $(PPC_DIFF)/cases.cpp ../runtime/recomp.mk
	mkdir -p $(@D)
	cp $(PPC_DIFF)/cases.ll $(@D)/code.ll
	$(MAKE) -C $(@D) -f $(RUNTIME)/recomp.mk RUNTIME=$(RUNTIME) RPX_INNER=1 $(addprefix MARCH=,$(call GUEST_MARCH,$*)) code.o
$(PPC_DIFF)/%/test: $(PPC_DIFF)/%/code.o $(call guest,ppc_diff_test ppc-diff/cases ir_host)
	$(CXX) -o $@ $^
.SECONDARY: $(foreach level,$(GUEST_LEVELS),$(PPC_DIFF)/$(level)/code.o $(PPC_DIFF)/$(level)/test)

# The same cases through the interpreter for generated code.
check-ppc-interpreter: $(BUILD)/ppc_interpreter_test ; $<
$(BUILD)/ppc_interpreter_test: $(call guest,ppc_interpreter_test ppc-diff/cases ir_host) $(PPC_DIFF)/default/code.o

# The helpers of ppc.h, which the host shares with recompiled code's rare paths.
.PHONY: $(addprefix check-ppc-helpers-,$(GUEST_LEVELS))
check-ppc-helpers: $(addprefix check-ppc-helpers-,$(GUEST_LEVELS))
$(addprefix check-ppc-helpers-,$(GUEST_LEVELS)): check-ppc-helpers-%: $(BUILD)/ppc-helpers/%
	$<
$(BUILD)/ppc-helpers/%: ppc_helpers_test.cpp ir_host.cpp ir_host.h ../runtime/ppc_support.cpp ../runtime/ppc.h
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(guest.flags) $(or $(call GUEST_MARCH,$*),$(addprefix -march=,$(firstword $(CPU_LEVELS)))) -o $@ $< ir_host.cpp

# Tools and scripts.

check-shot-diff: ; python3 shot_diff_test.py
check-render-gate:
	python3 render_gate_test.py
	python3 conformance/regression_test.py
	python3 conformance/functional_test.py
	python3 conformance/downstream_test.py
	python3 conformance/depth_use_test.py
	python3 conformance/texture_use_test.py
	python3 conformance/functional_report_test.py
check-compare-vtx: ; python3 compare_vtx_test.py
check-clean-stale: ; python3 clean_stale_test.py
check-spike: ; python3 spike_test.py
check-bench:
	python3 bench_test.py
	python3 bench_monitor_test.py
check-guard-tool: ; python3 guard_tool_test.py
check-behavior: ; python3 behavior/compare_test.py
check-skip-host: ; python3 skip_host_test.py
check-host-header: ; python3 host_header_test.py
check-setup: ; python3 setup_test.py
check-shell: ; python3 shell_test.py
check-changed-select: ; python3 check_changed_test.py
check-windows: ; python3 windows_test.py

# The Menu golden needs the locally prepared real bundles and private test NAND.
check-latte-menu:
	python3 latte_menu_test.py run "$(abspath ../build/run-output)/latte-menu-$$(date +%s%N)"

# Latte conformance (conformance/README.md): runs the generated suites on the host and compares them
# bit for bit with console results from homebrew/gx2_conformance.rpx. Skips without results.
# CONFORMANCE_DRIVERS lists NAME or NAME=ICD_JSON entries; empty uses the default Vulkan device.
CONFORMANCE_RESULTS ?= $(BUILD)/conformance/console
CONFORMANCE_DRIVERS ?=
CONFORMANCE_REPORT ?= $(BUILD)/conformance/alu_report.md
CONFORMANCE_TEX_REPORT ?= $(BUILD)/conformance/tex_report.md
CONFORMANCE_VTX_REPORT ?= $(BUILD)/conformance/vtx_report.md
CONFORMANCE_CONFIGS = $(foreach n,$(or $(foreach d,$(CONFORMANCE_DRIVERS),$(firstword $(subst =, ,$(d)))),default),\
    $(n)-direct $(n)-shaderc)
CONFORMANCE_SUITES = $(basename $(notdir $(wildcard $(CONFORMANCE_RESULTS)/*.result)))
CONFORMANCE_ALU = $(filter-out tex_% vtx_%,$(CONFORMANCE_SUITES))
CONFORMANCE_TEX = $(filter tex_%,$(CONFORMANCE_SUITES))
CONFORMANCE_VTX = $(filter vtx_%,$(CONFORMANCE_SUITES))
check-conformance:
	@if [ -z "$(CONFORMANCE_SUITES)" ]; then \
		echo "check-conformance: no console results in $(CONFORMANCE_RESULTS), skipping"; exit 0; fi; \
	set -e; \
	$(MAKE) $(BUILD)/gx2_vk_raster_test; \
	python3 conformance/gen_alu.py $(BUILD)/conformance/suites; \
	python3 conformance/gen_tex.py $(BUILD)/conformance/suites; \
	python3 conformance/gen_vtx.py $(BUILD)/conformance/suites; \
	python3 conformance/run_host.py $(BUILD)/gx2_vk_raster_test $(BUILD)/conformance/suites $(BUILD)/conformance/host \
		--console $(CONFORMANCE_RESULTS) \
		$(foreach d,$(CONFORMANCE_DRIVERS),--driver $(d)) $(foreach s,$(CONFORMANCE_SUITES),--suite $(s)); \
	$(if $(CONFORMANCE_ALU),python3 conformance/compare.py $(BUILD)/conformance/suites $(CONFORMANCE_RESULTS) \
		$(BUILD)/conformance/host $(CONFORMANCE_REPORT) $(foreach s,$(CONFORMANCE_ALU),--suite $(s)) \
		$(foreach c,$(CONFORMANCE_CONFIGS),--config $(c));) \
	$(if $(CONFORMANCE_TEX),python3 conformance/compare_tex.py $(BUILD)/conformance/suites $(CONFORMANCE_RESULTS) \
		$(BUILD)/conformance/host $(CONFORMANCE_TEX_REPORT) $(foreach s,$(CONFORMANCE_TEX),--suite $(s)) \
		$(foreach c,$(CONFORMANCE_CONFIGS),--config $(c));) \
	$(if $(CONFORMANCE_VTX),python3 conformance/compare_vtx.py $(BUILD)/conformance/suites $(CONFORMANCE_RESULTS) \
		$(BUILD)/conformance/host $(CONFORMANCE_VTX_REPORT) $(foreach s,$(CONFORMANCE_VTX),--suite $(s)) \
		$(foreach c,$(CONFORMANCE_CONFIGS),--config $(c));)

# Micro-benchmarks (bench/run_microbench.py). run_microbench.py skips gpu if no Vulkan device is present (exit 77);
# check-microbench-gpu is part of check-vulkan, where a Vulkan device is mandatory and exit 77 fails.
check-microbench: bench-cpu bench-sched
	python3 bench/microbench_test.py $(BUILD)/bench
check-microbench-gpu: bench-gpu
	$(BUILD)/bench/gpu_bench --quick
bench-cpu: $(BUILD)/bench/cpu_bench $(BUILD)/bench/bench_kernels
bench-sched: $(BUILD)/bench/sched_bench
bench-gpu: $(BUILD)/bench/gpu_bench
bench-vk-native: $(BUILD)/bench/vk_native_bench

$(BUILD)/bench/%_bench:
	@mkdir -p $(@D)
	$(LINK)

$(BUILD)/bench/bench_kernels: bench/bench_kernels.rs $(RECOMPILER_SOURCES)
	mkdir -p $(@D)
	cargo build --quiet --locked --manifest-path ../Cargo.toml --example bench_kernels --message-format=json-render-diagnostics | \
	    python3 -c 'import json, shutil, sys; shutil.copy(*[json.loads(l)["executable"] for l in sys.stdin if "\"executable\":\"" in l], sys.argv[1])' $@
$(BUILD)/bench/kernels.cpp: $(BUILD)/bench/bench_kernels
	$< $@ $(BUILD)/bench/code.ll
$(BUILD)/bench/code.o: $(BUILD)/bench/kernels.cpp ../runtime/recomp.mk
	$(MAKE) -C $(@D) -f $(RUNTIME)/recomp.mk RUNTIME=$(RUNTIME) RPX_INNER=1 code.o
$(BUILD)/bench/cpu_bench: $(call opt,bench/cpu_bench bench/kernels) $(call guest,ir_host) $(BUILD)/bench/code.o

$(BUILD)/bench/sched_bench: $(call opt,bench/sched_bench $(PLATFORM))
$(call opt,bench/sched_bench): private FLAGS := $(SECTIONS)
$(BUILD)/bench/sched_bench: private LIBS += -Wl,--gc-sections

# The renderer as host.mk optimizes it, not as the tests do.
$(BUILD)/bench/gpu_bench: $(call opt-vk,bench/gpu_bench $(RENDERER_VK)) $(call opt,$(RENDERER_PLAIN))
$(call opt-vk,bench/gpu_bench): private FLAGS = -Wno-unused-function -Wno-unused-variable $(PIPELINE_FLAGS)
$(call opt-vk,runtime/gx2_vk_prewarm): private FLAGS := -DGX2_EMITTER_ID='"bench"'
$(BUILD)/bench/gpu_bench: private LIBS += $(PIPELINE_WRAPS) $(VK_LIBS)

# The frames of homebrew/gx2_bench.c in plain Vulkan.
$(BUILD)/bench/vk_native_bench: $(call opt-vk,bench/vk_native_bench runtime/gx2_vk_scan $(DEVICE) $(SHADERS)) \
    $(call opt,runtime/gx2_surface $(PLATFORM))
$(BUILD)/bench/vk_native_bench: private LIBS += $(VK_LIBS)
