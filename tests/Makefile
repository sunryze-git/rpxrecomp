# Host unit tests for runtime units that do not depend on the guest. Run: make -C tests check
# (display_test needs SDL3 and a GPU driver, as in the recomp shell).
CXX ?= c++
.DEFAULT_GOAL := check
BUILD ?= ../build/recomp/tests
# The console's own configuration files (config/ and proc/prefs/); the ucdb test skips them if absent.
UCDB_REAL_FILES ?= ../build/dumps/console/system
DEBUG_FLAGS ?= -g1
CXXFLAGS := -O1 $(DEBUG_FLAGS) -std=c++20 -Wall -I../runtime -I../platform
TARGET_MACHINE := $(shell $(CXX) -dumpmachine)
ifneq ($(findstring linux,$(TARGET_MACHINE)),)
ifneq ($(shell command -v mold),)
$(BUILD)/%_test $(BUILD)/%_test_tsan: private CXXFLAGS += -fuse-ld=mold
endif
endif

.PHONY: check check-ui check-latte-menu check-vulkan check-mods
# A CPU readback inside a GPU-only scope fails the Vulkan checks. strict-readback turns it off itself
# to cover the warning path. Cases with RECOMP_VK_READBACK_STRICT=0 still reach CPU fallbacks during
# draws: format reinterpretation in sample_fast, and coverage reconciliation or target replacement in
# color_fast.
CHECK_VULKAN_TARGETS := check-vulkan check-vulkan-plan check-vulkan-raster check-vulkan-upload check-vulkan-hle \
    check-draw-lookups check-vulkan-resources check-vulkan-replay
$(CHECK_VULKAN_TARGETS): export RECOMP_VK_READBACK_STRICT := 1
.PHONY: check-vulkan-wsi
check-vulkan-wsi: $(BUILD)/gx2_vk_display_test
	python3 gx2_vk_wsi.py $< $(VK_ICDS)
check: check-vulkan
check-vulkan: $(BUILD)/gx2_vk_display_test $(BUILD)/gx2_shader_abi_test
	$(BUILD)/gx2_shader_abi_test
	python3 gx2_vk_gate.py $(BUILD)/gx2_vk_display_test
	python3 gx2_vk_validation_test.py $(BUILD)/gx2_vk_display_test $(BUILD)/gx2_vk_raster_test

check-vulkan: check-vulkan-plan
.PHONY: check-vulkan-plan
check-vulkan-plan: $(BUILD)/gx2_vk_plan_test
	$<
$(BUILD)/gx2_vk_plan_test: gx2_vk_plan_test.cpp ../runtime/gx2_vk_plan.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ gx2_vk_plan_test.cpp

check-vulkan: check-vulkan-raster
.PHONY: check-vulkan-raster
# Each line is a process of its own, so several run at a time. Lower VULKAN_JOBS on a small GPU.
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
	RECOMP_VK_VALIDATION=1 $< cpu-surface-copy
	RECOMP_VK_VALIDATION=1 $< gpu-surface-copy
	RECOMP_VK_VALIDATION=1 $< narrow-mip-copy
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
	RECOMP_VK_VALIDATION=1 $< by-level-mip-uploads
	RECOMP_VK_VALIDATION=1 $< foreground-depth-words
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 $< depth-clear-replaced-target
	RECOMP_VK_VALIDATION=1 $< foreground-surfaces
	RECOMP_VK_VALIDATION=1 $< foreground-msaa
	RECOMP_VK_VALIDATION=1 $< foreground-msaa-raw-depth
	RECOMP_VK_VALIDATION=1 $< hle-saved-frames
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

VULKAN_RENDERER_SOURCES = $(wildcard ../runtime/gx2_vk_*.cpp) ../runtime/gx2_surface.cpp \
    ../runtime/gx2_shader.cpp ../runtime/gx2_shader_vk.cpp ../runtime/latte_render.cpp ../runtime/latte_cp.cpp \
    ../runtime/logs.cpp ../runtime/mods.cpp ../runtime/platform_posix.cpp ../runtime/shader_files.cpp ../runtime/title_link.cpp
VK_RASTER_OBJECTS = $(patsubst ../runtime/%.cpp,$(BUILD)/vk-objects/%.o,$(VULKAN_RENDERER_SOURCES))
VK_RASTER_CFLAGS = $(shell pkg-config --cflags sdl3 vulkan shaderc)
TEXEL_OBJDIR := $(BUILD)/vk-objects
include ../runtime/texel-shaders.mk
TEXEL_TEST_FLAGS := $(if $(TEXEL_SPV),-DGX2_PRECOMPILED_TEXELS -I$(TEXEL_OBJDIR))
ifeq ($(shell uname -s),Linux)
ZERO_ALLOC_FLAGS = -DGX2_WRAP_MALLOC -Wl,--wrap=malloc,--wrap=free,--version-script=gx2_zero_alloc.map -rdynamic
ZERO_ALLOC_FLAGS += -Wl,--wrap=vkCmdDrawIndexed,--wrap=vkCmdDispatch,--wrap=vkUpdateDescriptorSets
VK_PIPELINE_TEST_CPPFLAGS = -DGX2_TEST_WRAP_PIPELINE $(TEXEL_TEST_FLAGS)
VK_PIPELINE_TEST_LDFLAGS = -Wl,--wrap=vkCreateGraphicsPipelines,--wrap=vkCreateComputePipelines,--wrap=vkCmdBeginRendering,--wrap=vkCmdSetViewport,--wrap=vkGetPhysicalDeviceFormatProperties
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=shaderc_compile_into_spv,--wrap=vmaCreateBufferWithAlignment
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkGetPhysicalDeviceImageFormatProperties2,--wrap=vmaCreateImage
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCreateQueryPool,--wrap=vkDestroyQueryPool
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkGetQueryPoolResults
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCmdBindPipeline,--wrap=fsync,--wrap=fwrite
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCmdSetBlendConstants,--wrap=vkCmdSetDepthBias,--wrap=vkCmdSetStencilReference
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCmdSetStencilCompareMask,--wrap=vkCmdSetStencilWriteMask
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkUpdateDescriptorSets,--wrap=vkCmdPushConstants
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCmdDispatch,--wrap=vkCmdClearDepthStencilImage,--wrap=vkCmdClearColorImage,--wrap=vkCmdResolveImage
VK_PIPELINE_TEST_LDFLAGS += -Wl,--wrap=vkCmdPipelineBarrier2,--wrap=vkGetDeviceProcAddr,--wrap=vkCmdCopyImage
endif
$(BUILD)/vk-objects/%.o: ../runtime/%.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) -MMD -MP -c $< -o $@
GX2_EMITTER_SOURCES := $(sort $(wildcard ../runtime/gx2_shader*.cpp ../runtime/gx2_shader*.h))
$(BUILD)/vk-objects/gx2_vk_prewarm.o: $(GX2_EMITTER_SOURCES)
$(BUILD)/vk-objects/gx2_vk_prewarm.o: VK_RASTER_CFLAGS += -DGX2_EMITTER_ID='"$(shell sha256sum $(GX2_EMITTER_SOURCES) | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)"'
$(BUILD)/vk-objects/latte_gpu_test.o: latte_gpu_test.cpp gpu_host_stubs.h process_stubs.h Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) $(VK_PIPELINE_TEST_CPPFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/vk-objects/latte_cache_test.o: latte_cache_test.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/gx2_vk_raster_test: $(BUILD)/vk-objects/latte_gpu_test.o $(BUILD)/vk-objects/latte_cache_test.o $(VK_RASTER_OBJECTS)
	$(CXX) $(CXXFLAGS) $(VK_PIPELINE_TEST_LDFLAGS) -o $@ $^ $(shell pkg-config --libs sdl3 vulkan shaderc zlib) -lpthread
check-vulkan: check-vulkan-replay
.PHONY: check-vulkan-replay
check-vulkan-replay: $(BUILD)/latte_replay_test
	RECOMP_VK_VALIDATION=1 $<
$(BUILD)/latte_replay_test: latte_replay_test.cpp gpu_host_stubs.h process_stubs.h ../runtime/latte_tcl.cpp $(BUILD)/vk-objects/latte_capture.o $(BUILD)/vk-objects/latte_replay.o $(VK_RASTER_OBJECTS)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) -o $@ $< $(filter %.o,$^) $(shell pkg-config --libs sdl3 vulkan shaderc zlib) -lpthread
-include $(BUILD)/vk-objects/latte_capture.d $(BUILD)/vk-objects/latte_replay.d
check-vulkan: check-vulkan-zero-alloc
.PHONY: check-vulkan-zero-alloc
check-vulkan-zero-alloc: $(BUILD)/gx2_zero_alloc_test
	RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=1 $<
$(BUILD)/gx2_zero_alloc_test: gx2_zero_alloc_test.cpp gpu_host_stubs.h process_stubs.h gx2_zero_alloc.map $(VK_RASTER_OBJECTS)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) $(ZERO_ALLOC_FLAGS) -o $@ $< $(VK_RASTER_OBJECTS) $(shell pkg-config --libs sdl3 vulkan shaderc zlib) -lpthread
-include $(VK_RASTER_OBJECTS:.o=.d) $(BUILD)/vk-objects/latte_gpu_test.d $(BUILD)/vk-objects/latte_cache_test.d

VULKAN_SOURCES = ../runtime/platform_posix.cpp ../runtime/gx2_vk_bindings.cpp ../runtime/gx2_vk_debug.cpp ../runtime/gx2_vk_device.cpp ../runtime/gx2_vk_display.cpp ../runtime/gx2_vk_filter.cpp ../runtime/gx2_vk_recorder.cpp ../runtime/gx2_vk_scale.cpp ../runtime/gx2_vk_scan.cpp ../runtime/gx2_vk_vma.cpp ../runtime/gx2_surface.cpp
SHADER_SOURCES = ../runtime/gx2_shader.cpp ../runtime/gx2_shader_vk.cpp
SHADER_OBJECTS := $(patsubst ../runtime/%.cpp,$(BUILD)/vk-objects/%.o,$(SHADER_SOURCES))
VULKAN_OBJECTS := $(patsubst ../runtime/%.cpp,$(BUILD)/vk-objects/%.o,$(VULKAN_SOURCES))
$(BUILD)/vk-objects/gx2_shader_reflect.o: gx2_shader_reflect.cpp gx2_shader_reflect.h
	mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) -MMD -MP -c $< -o $@
-include $(BUILD)/vk-objects/gx2_shader_reflect.d
check-vulkan: check-vulkan-upload
.PHONY: check-vulkan-upload
check-vulkan-upload: $(BUILD)/gx2_vk_upload_test
	RECOMP_VK_VALIDATION=1 $<
$(BUILD)/gx2_vk_upload_test: gx2_vk_upload_test.cpp $(patsubst ../runtime/%.cpp,$(BUILD)/vk-objects/%.o,$(VULKAN_SOURCES) $(SHADER_SOURCES))
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) -o $@ $^ $(shell pkg-config --libs sdl3 vulkan shaderc) -lpthread

ABI_FIXTURES = fixtures/gx2_shader_abi/sample_vs.spv fixtures/gx2_shader_abi/sample_ps.spv
$(BUILD)/gx2_shader_abi_test: gx2_shader_abi_test.cpp $(SHADER_OBJECTS) $(BUILD)/vk-objects/gx2_shader_reflect.o $(wildcard ../runtime/gx2_shader*.h) $(ABI_FIXTURES) $(TEXEL_SPV)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(TEXEL_TEST_FLAGS) -o $@ $< $(SHADER_OBJECTS) $(BUILD)/vk-objects/gx2_shader_reflect.o $(shell pkg-config --cflags --libs shaderc vulkan)

ifeq ($(shell uname -s),Linux)
VK_WSI_TEST_FLAGS = -DGX2_TEST_WRAP_WSI -Wl,--wrap=vkAcquireNextImageKHR,--wrap=vkQueuePresentKHR,--wrap=vkBeginCommandBuffer,--wrap=vkQueueSubmit2,--wrap=vkCmdPipelineBarrier2,--wrap=vkGetDeviceProcAddr
endif
VK_FIXTURES = gx2_vk_display_test.cpp gx2_vk_bindings_test.cpp gx2_vk_scan_test.cpp
$(BUILD)/gx2_vk_display_test: $(VK_FIXTURES) $(VULKAN_OBJECTS) $(SHADER_OBJECTS) $(wildcard ../runtime/gx2_vk_*.h) ../runtime/gx2_shader_abi.h ../runtime/display_selection.h ../runtime/display_geometry.h Makefile
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(VK_WSI_TEST_FLAGS) -DGX2_ABI_FIXTURES='"$(abspath fixtures/gx2_shader_abi)"' -o $@ $(VK_FIXTURES) $(VULKAN_OBJECTS) $(SHADER_OBJECTS) $(shell pkg-config --cflags --libs sdl3 vulkan shaderc) -lpthread

.PHONY: check-vulkan-hle
check-vulkan: check-vulkan-hle
check-vulkan-hle: $(BUILD)/display_test
	RECOMP_VK_VALIDATION=1 $(BUILD)/display_test
	RECOMP_VK_VALIDATION=1 $(BUILD)/display_test stop

check: check-ui check-latte $(BUILD)/process_test
check: $(BUILD)/nand_test $(BUILD)/mods_test $(BUILD)/ios_test $(BUILD)/ios_test_tsan $(BUILD)/iosu_test $(BUILD)/crypto_test $(BUILD)/net_test $(BUILD)/kernel_test $(BUILD)/ucdb_test $(BUILD)/audio_test $(BUILD)/title_link_test $(BUILD)/isolation_test $(BUILD)/title_rules_test $(BUILD)/bsp_test $(BUILD)/logs_test $(BUILD)/clock_test $(BUILD)/crash_test $(BUILD)/geometry_test $(BUILD)/gamepad_test $(BUILD)/coreinit_test
	$(BUILD)/nand_test
	$(BUILD)/mods_test
	$(BUILD)/ios_test
	TSAN_OPTIONS=halt_on_error=1 $(BUILD)/ios_test_tsan
	$(BUILD)/iosu_test
	$(BUILD)/crypto_test
	$(BUILD)/net_test
	$(BUILD)/net_test offline
	$(BUILD)/net_test default
	$(BUILD)/net_test policy
	$(BUILD)/kernel_test
	$(BUILD)/audio_test
	$(BUILD)/title_link_test
	$(BUILD)/isolation_test
	$(BUILD)/title_rules_test
	UCDB_REAL_FILES=$(UCDB_REAL_FILES) $(BUILD)/ucdb_test
	$(BUILD)/bsp_test
	$(BUILD)/logs_test
	$(BUILD)/clock_test
	$(BUILD)/crash_test
	$(BUILD)/geometry_test
	$(BUILD)/gamepad_test
	$(BUILD)/coreinit_test
	$(BUILD)/process_test

.PHONY: check-latte
check-latte: $(BUILD)/latte_tcl_test $(BUILD)/latte_test $(BUILD)/latte_capture_test
	$(BUILD)/latte_capture_test
	$(BUILD)/latte_tcl_test
	RECOMP_LATTE_RENDER=0 $(BUILD)/latte_tcl_test
	$(BUILD)/latte_test
	RECOMP_WRITE_TRACKER=async $(BUILD)/latte_test

check-ui: check-console-cli check-modstore check-modcatalog $(BUILD)/preferences_test $(BUILD)/crashreport_test $(BUILD)/session_test $(BUILD)/window_test $(BUILD)/label_test $(BUILD)/guestview_test $(BUILD)/nandstore_test $(BUILD)/consolestore_test $(BUILD)/titles_test $(BUILD)/discord_test $(BUILD)/ui_logs_test $(BUILD)/buildprogress_test
	$(BUILD)/buildprogress_test
	$(BUILD)/preferences_test
	$(BUILD)/crashreport_test
	QT_QPA_PLATFORM=offscreen $(BUILD)/session_test
	QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/window_test $(BUILD)/qml
	QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=1.25 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=1.5 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/label_test $(BUILD)/qml
	QT_SCALE_FACTOR=2 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/label_test $(BUILD)/qml
	QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software $(BUILD)/guestview_test
	$(BUILD)/nandstore_test
	$(BUILD)/consolestore_test
	$(BUILD)/titles_test
	$(BUILD)/discord_test
	$(BUILD)/ui_logs_test

# The Menu golden needs the locally prepared real bundles and private test NAND.
check-latte-menu:
	python3 latte_menu_test.py run "$(abspath ../build/run-output)/latte-menu-$$(date +%s%N)"

$(BUILD)/nand_test: nand_test.cpp check.h files.h ../runtime/nand.cpp ../runtime/nand.h ../runtime/platform.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ nand_test.cpp ../runtime/nand.cpp ../runtime/platform_posix.cpp -lpthread

check-mods: $(BUILD)/mods_test
	$<

$(BUILD)/test_mod_plugin.so: mods_test.cpp ../runtime/recomp_mod_abi.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CC) -std=gnu11 -Wall -isystem ../runtime -x c -DTEST_MOD_PLUGIN -fPIC -shared -o $@ $<

MOD_SOURCES := ../runtime/mods.cpp ../runtime/platform_posix.cpp
MOD_HEADERS := ../runtime/bundle_status.h ../runtime/mods.h ../runtime/recomp_mod_abi.h ../runtime/recomp_abi.h ../runtime/clock.h ../runtime/platform.h
$(BUILD)/mods_test: mods_test.cpp $(MOD_SOURCES) $(MOD_HEADERS) $(BUILD)/test_mod_plugin.so
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ mods_test.cpp $(MOD_SOURCES) -lpthread -ldl

IOS_TEST_SOURCES := ../runtime/ios.cpp ../runtime/ios_nodev.cpp ../runtime/ios_fsa.cpp ../runtime/nand.cpp ../runtime/platform_posix.cpp
$(BUILD)/ios_test: ios_test.cpp check.h process_stubs.h $(IOS_TEST_SOURCES) ../runtime/ios.h ../runtime/fs.h ../runtime/nand.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ ios_test.cpp $(IOS_TEST_SOURCES) -lpthread

$(BUILD)/ios_test_tsan: ios_test.cpp check.h process_stubs.h $(IOS_TEST_SOURCES) ../runtime/ios.h ../runtime/fs.h ../runtime/nand.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ ios_test.cpp $(IOS_TEST_SOURCES) -lpthread

check: check-fsa-races
.PHONY: check-fsa-races
check-fsa-races: $(BUILD)/fsa_race_test
	$<
FSA_RACE_SOURCES := ../runtime/ios.cpp ../runtime/ios_fsa.cpp ../runtime/nand.cpp ../runtime/platform_posix.cpp
$(BUILD)/fsa_race_test: fsa_race_test.cpp process_stubs.h $(FSA_RACE_SOURCES) ../runtime/ios.h ../runtime/fs.h ../runtime/nand.h ../runtime/kernel.h ../runtime/platform.h ../runtime/runtime.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ fsa_race_test.cpp $(FSA_RACE_SOURCES) -lpthread

$(BUILD)/iosu_test: iosu_test.cpp ../runtime/iosu.cpp ../runtime/iosu_ipc.cpp ../runtime/platform_posix.cpp ../runtime/platform.h ../runtime/rpx_source.cpp ../runtime/rpx_source.h ../runtime/iosu_kernel.h ../runtime/clock.h ../runtime/ios.h ../runtime/arm.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ iosu_test.cpp ../runtime/platform_posix.cpp ../runtime/rpx_source.cpp -lcrypto -lz -lpthread -ldl

NET_SOURCES := ../runtime/ios.cpp ../runtime/ios_socket.cpp ../runtime/ios_nssl.cpp ../runtime/ios_ncl.cpp ../runtime/nand.cpp ../runtime/ucdb.cpp ../runtime/platform_posix.cpp
$(BUILD)/net_test: net_test.cpp check.h process_stubs.h $(NET_SOURCES) ../runtime/net.h ../runtime/net_host.h ../runtime/ios.h ../runtime/runtime.h ../runtime/nand.h ../runtime/fs.h ../runtime/ucdb.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ net_test.cpp $(NET_SOURCES) $(shell pkg-config --cflags --libs libssl libcrypto) -lpthread

$(BUILD)/crypto_test: crypto_test.cpp ../runtime/ios_crypto.cpp ../runtime/arm.h ../runtime/ios.h ../runtime/iosu.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ crypto_test.cpp ../runtime/ios_crypto.cpp $(shell pkg-config --cflags --libs libcrypto)

$(BUILD)/kernel_test: kernel_test.cpp check.h process_stubs.h ../runtime/kernel.cpp ../runtime/coreinit_proc.cpp ../runtime/kernel.h ../runtime/runtime.h ../runtime/ppc.h ../runtime/latte_pipe.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ kernel_test.cpp ../runtime/kernel.cpp -lpthread

check: check-threads
.PHONY: check-threads
check-threads: $(BUILD)/threads_test
	$<
$(BUILD)/threads_test: threads_test.cpp process_stubs.h ../runtime/threads.cpp ../runtime/platform_posix.cpp ../runtime/kernel.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ threads_test.cpp ../runtime/platform_posix.cpp -lpthread

$(BUILD)/fiber_bundle.o: fiber_bundle.c ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CC) -O2 -fPIC -I../runtime -c -o $@ $<

check: check-contexts
.PHONY: check-contexts
check-contexts: $(BUILD)/contexts_test
	$<
$(BUILD)/contexts_test: contexts_test.cpp process_stubs.h $(BUILD)/fiber_bundle.o ../runtime/threads.cpp ../runtime/contexts.cpp ../runtime/platform_posix.cpp ../runtime/kernel.h ../runtime/runtime.h ../runtime/host_cores.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -O2 -fPIC -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ contexts_test.cpp $(BUILD)/fiber_bundle.o ../runtime/platform_posix.cpp -lpthread

check: check-sched-races
.PHONY: check-sched-races
check-sched-races: $(BUILD)/sched_race_test
	$<
$(BUILD)/sched_race_test: sched_race_test.cpp process_stubs.h ../runtime/threads.cpp ../runtime/contexts.cpp ../runtime/platform_posix.cpp ../runtime/kernel.h ../runtime/runtime.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ sched_race_test.cpp ../runtime/platform_posix.cpp -lpthread

check: check-switch-races
.PHONY: check-switch-races
check-switch-races: $(BUILD)/switch_race_test
	$<
$(BUILD)/switch_race_test: switch_race_test.cpp process_stubs.h ../runtime/threads.cpp ../runtime/contexts.cpp ../runtime/kernel.cpp ../runtime/platform_posix.cpp ../runtime/avm.h ../runtime/frame_timeline.h ../runtime/gx2.h ../runtime/ios.h ../runtime/iosu.h ../runtime/kernel.h ../runtime/platform.h ../runtime/runtime.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -MMD -MP -o $@ switch_race_test.cpp ../runtime/platform_posix.cpp -lpthread
-include $(BUILD)/switch_race_test.d

$(BUILD)/bsp_test: bsp_test.cpp ../runtime/ios_bsp.cpp ../runtime/ios.h ../runtime/iosu.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ bsp_test.cpp -lpthread

.PHONY: check-shader-files
check: check-shader-files
check-shader-files: $(BUILD)/shader_files_test
	$<
$(BUILD)/shader_files_test: shader_files_test.cpp ../runtime/shader_files.cpp ../runtime/shader_files.h ../runtime/host_cores.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $@ shader_files_test.cpp ../runtime/shader_files.cpp

.PHONY: check-rpx-source
check: check-rpx-source
check-rpx-source: $(BUILD)/rpx_source_test
	$<

$(BUILD)/rpx_source_test: rpx_source_test.cpp ../runtime/rpx_source.cpp ../runtime/rpx_source.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ rpx_source_test.cpp ../runtime/rpx_source.cpp -lcrypto -lz

.PHONY: check-import-trace
check: check-import-trace
check-import-trace: $(BUILD)/import_trace_test
	$<

$(BUILD)/import_trace_test: import_trace_test.cpp ../runtime/import_trace.h ../runtime/recomp_abi.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $< -pthread -lz

.PHONY: check-input
check: check-input
check-input: $(BUILD)/input_test
	$<

$(BUILD)/input_test: input_test.cpp process_stubs.h ../runtime/input.cpp ../runtime/hle_wpad.cpp ../runtime/hle_drc.cpp ../runtime/input_recording.h ../runtime/runtime.h ../runtime/pad_input.h ../runtime/ppc.h ../runtime/ucdb.cpp ../runtime/ucdb.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ input_test.cpp ../runtime/ucdb.cpp ../runtime/platform_posix.cpp

$(BUILD)/coreinit_test: coreinit_test.cpp process_stubs.h ../runtime/coreinit.cpp ../runtime/hle_coreinit.cpp ../runtime/memory.cpp ../runtime/ucdb.cpp ../runtime/ucdb.h ../runtime/platform_posix.cpp ../runtime/kernel.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ coreinit_test.cpp -lpthread

$(BUILD)/process_test: process_test.cpp $(MOD_SOURCES) $(MOD_HEADERS) ../runtime/nand.cpp ../runtime/nand.h ../runtime/rpx_source.cpp ../runtime/rpx_source.h ../runtime/core.cpp ../runtime/frontend.h ../runtime/title_source.h ../runtime/ppc_interpreter.cpp ../runtime/kernel.h ../runtime/package.h ../runtime/runtime.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ process_test.cpp ../runtime/ppc_interpreter.cpp $(MOD_SOURCES) ../runtime/nand.cpp ../runtime/rpx_source.cpp -lcrypto -lz -lpthread -ldl

$(BUILD)/moc_preferences.cpp: ../ui/preferences.h ../ui/cafe_ui.h ../runtime/frontend.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Qml) $< -o $@

$(BUILD)/preferences_test: preferences_test.cpp ../ui/preferences.cpp ../ui/controllers.cpp $(BUILD)/moc_preferences.cpp $(BUILD)/moc_controllers.cpp ../ui/latinkey.h ../runtime/display_controls.h ../runtime/display_gamepad.h ../runtime/pad_profile.h ../runtime/pad_setup.h
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml vulkan sdl3)

$(BUILD)/moc_controllers.cpp: ../ui/controllers.h ../ui/cafe_ui.h ../runtime/frontend.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Qml) $< -o $@

$(BUILD)/moc_nandstore.cpp: ../platform/nandstore.h ../platform/buildprogress.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Core) $< -o $@

CATALOG_SOURCES := ../platform/titlecatalog.cpp ../platform/titlecatalog.h
NANDSTORE_SOURCES := ../platform/nandstore.cpp $(BUILD)/moc_nandstore.cpp $(MOD_SOURCES)

.PHONY: check-modstore
check-modstore: $(BUILD)/modstore_test
	$<

.PHONY: check-modcatalog
check-modcatalog: $(BUILD)/modcatalog_test
	$<

$(BUILD)/moc_modcatalog.cpp: ../platform/modcatalog.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Core Qt6Network) $< -o $@

$(BUILD)/moc_modstore.cpp: ../platform/modstore.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Core) $< -o $@

$(BUILD)/modstore_test: modstore_test.cpp qt_write.h ../platform/modstore.cpp ../platform/cemurules.cpp $(BUILD)/moc_modstore.cpp $(NANDSTORE_SOURCES)
$(BUILD)/modcatalog_test: modcatalog_test.cpp catalog_server.h qt_write.h ../platform/modcatalog.cpp $(BUILD)/moc_modcatalog.cpp ../platform/modstore.cpp ../platform/cemurules.cpp $(BUILD)/moc_modstore.cpp $(NANDSTORE_SOURCES)
$(BUILD)/nandstore_test: nandstore_test.cpp $(NANDSTORE_SOURCES)
$(BUILD)/consolestore_test: consolestore_test.cpp qt_write.h ../platform/consolestore.cpp $(BUILD)/moc_consolestore.cpp ../runtime/ucdb.cpp $(NANDSTORE_SOURCES)

$(BUILD)/modstore_test $(BUILD)/modcatalog_test $(BUILD)/nandstore_test $(BUILD)/consolestore_test: $(MOD_HEADERS) ../platform/cemurules.h
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Core Qt6Network) -lpthread -ldl

$(BUILD)/moc_titles.cpp: ../ui/titles.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Quick) $< -o $@

$(BUILD)/titles_test: titles_test.cpp qt_write.h ../ui/titles.cpp $(CATALOG_SOURCES) $(BUILD)/moc_titles.cpp $(NANDSTORE_SOURCES) $(MOD_HEADERS)
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml Qt6Quick vulkan) -lpthread -ldl

$(BUILD)/moc_consolestore.cpp: ../platform/consolestore.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Core) $< -o $@

$(BUILD)/moc_logs.cpp: ../ui/logs.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Qml) $< -o $@

$(BUILD)/ui_logs_test: ui_logs_test.cpp ../ui/logs.cpp $(BUILD)/moc_logs.cpp
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $^ $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml)

$(BUILD)/crashreport_test: crashreport_test.cpp ../ui/crashreport.cpp ../ui/crashreport.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Core)

$(BUILD)/moc_session.cpp: ../ui/session.h ../ui/cafe_ui.h ../runtime/frontend.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Qml) $< -o $@

$(BUILD)/session_test: session_test.cpp qt_write.h ../ui/session.cpp ../ui/crashreport.cpp ../ui/discord.cpp ../ui/titles.cpp $(CATALOG_SOURCES) $(BUILD)/moc_session.cpp $(BUILD)/moc_titles.cpp $(NANDSTORE_SOURCES) $(MOD_HEADERS)
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml Qt6Quick Qt6Network vulkan) -lpthread -ldl

$(BUILD)/moc_shadercache.cpp: ../platform/shadercache.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Core) $< -o $@

$(BUILD)/moc_stores.cpp: ../ui/stores.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Qml) $< -o $@

.PHONY: check-console-cli
check-console-cli: $(BUILD)/rpx-services
	python3 console_cli_test.py $<

$(BUILD)/rpx-services: ../platform/cli.cpp $(CATALOG_SOURCES) ../platform/modstore.cpp ../platform/cemurules.cpp ../platform/shadercache.cpp ../platform/consolestore.cpp ../runtime/ucdb.cpp $(foreach name,modstore consolestore shadercache,$(BUILD)/moc_$(name).cpp) $(NANDSTORE_SOURCES) $(MOD_HEADERS) ../platform/cemurules.h
	$(CXX) $(CXXFLAGS) -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Core) -lpthread -ldl

$(BUILD)/window_test.moc: window_test.cpp
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Quick) $< -o $@

# The window's scene as a module that loads from its source files.
$(BUILD)/qml/Cafe/Ui/qmldir: $(wildcard ../ui/*.qml)
	rm -rf $(BUILD)/qml
	mkdir -p $(@D)
	ln -s $(abspath $^) $(@D)
	{ echo "module Cafe.Ui"; for file in $(basename $(notdir $^)); do \
	    case $$file in Theme|GameOptionList) printf 'singleton ' ;; esac; echo "$$file 1.0 $$file.qml"; done; } > $@

$(BUILD)/window_test: window_test.cpp catalog_server.h ../ui/typeface.h ../ui/stores.cpp $(BUILD)/moc_stores.cpp $(BUILD)/window_test.moc ../ui/session.cpp ../ui/crashreport.cpp ../ui/discord.cpp ../ui/titles.cpp $(CATALOG_SOURCES) ../ui/preferences.cpp ../ui/controllers.cpp ../ui/logs.cpp ../platform/modstore.cpp ../platform/cemurules.cpp ../platform/modcatalog.cpp ../platform/consolestore.cpp ../platform/shadercache.cpp ../runtime/ucdb.cpp $(foreach name,session titles preferences controllers logs modstore modcatalog consolestore shadercache,$(BUILD)/moc_$(name).cpp) $(NANDSTORE_SOURCES) $(MOD_HEADERS) $(BUILD)/qml/Cafe/Ui/qmldir
	$(CXX) $(CXXFLAGS) -fPIC -I../ui -I$(BUILD) -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml Qt6Quick Qt6QuickControls2 Qt6Network Qt6QuickTest Qt6Test vulkan) -lpthread -ldl

$(BUILD)/label_test: label_test.cpp ../ui/typeface.h ../ui/preferences.cpp $(BUILD)/moc_preferences.cpp $(BUILD)/qml/Cafe/Ui/qmldir
	$(CXX) $(CXXFLAGS) -fPIC -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml Qt6Quick Qt6QuickControls2 Qt6Test vulkan)

$(BUILD)/moc_guestview.cpp $(BUILD)/moc_remote.cpp: $(BUILD)/moc_%.cpp: ../ui/%.h ../ui/cafe_ui.h ../runtime/frontend.h ../runtime/title_source.h
	mkdir -p $(BUILD)
	$(shell pkg-config --variable=libexecdir Qt6Core)/moc $(shell pkg-config --cflags-only-I Qt6Quick Qt6Network) $< -o $@

$(BUILD)/guestview_test: guestview_test.cpp ../ui/guestview.cpp ../ui/mousecapture.cpp ../ui/mousecapture.h ../ui/remote.cpp $(BUILD)/moc_guestview.cpp $(BUILD)/moc_remote.cpp ../runtime/performance.h
	$(CXX) $(CXXFLAGS) -fPIC -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Gui Qt6Qml Qt6Quick Qt6Network Qt6Test vulkan)

$(BUILD)/discord_test: discord_test.cpp ../ui/discord.cpp ../ui/discord.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I../ui -o $@ $(filter %.cpp,$^) $(shell pkg-config --cflags --libs Qt6Network)

$(BUILD)/buildprogress_test: buildprogress_test.cpp ../platform/buildprogress.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I../ui -o $@ buildprogress_test.cpp

$(BUILD)/geometry_test: geometry_test.cpp ../runtime/display_geometry.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ geometry_test.cpp $(shell pkg-config --cflags sdl3)

$(BUILD)/gamepad_test: gamepad_test.cpp ../runtime/display_gamepad.h ../runtime/pad_input.h ../runtime/pad_profile.h ../runtime/pad_setup.h ../runtime/pad_script.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ gamepad_test.cpp $(shell pkg-config --cflags --libs sdl3)

$(BUILD)/title_link_test: title_link_test.cpp ../runtime/title_link.cpp ../runtime/title_link.h ../runtime/audio_output.h ../runtime/pad_input.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ title_link_test.cpp ../runtime/title_link.cpp $(shell pkg-config --cflags --libs sdl3) -lpthread

$(BUILD)/isolation_test: isolation_test.cpp ../runtime/isolation.cpp ../runtime/isolation.h ../runtime/platform_posix.cpp ../runtime/platform.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ isolation_test.cpp ../runtime/isolation.cpp ../runtime/platform_posix.cpp -lpthread

TITLE_RULES_SOURCES := ../runtime/title_rules.cpp ../runtime/isolation.cpp ../runtime/rpx_source.cpp ../runtime/logs.cpp ../runtime/platform_posix.cpp
$(BUILD)/title_rules_test: title_rules_test.cpp $(TITLE_RULES_SOURCES) ../runtime/title_rules.h ../runtime/isolation.h ../runtime/rpx_source.h ../runtime/runtime.h ../runtime/platform.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ title_rules_test.cpp $(TITLE_RULES_SOURCES) -lcrypto -lz -lpthread -ldl

$(BUILD)/audio_test: audio_test.cpp ../runtime/audio.cpp ../runtime/audio_output.h ../runtime/title_link.h ../runtime/kernel.h ../runtime/runtime.h ../runtime/ppc.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ audio_test.cpp $(shell pkg-config --cflags --libs sdl3) -lpthread

DISPLAY_TEST_OBJECTS := $(addprefix $(BUILD)/vk-objects/,gx2_vk_host.o mods.o title_link.o) $(filter-out %/gx2_vk_scan.o %/gx2_surface.o,$(VULKAN_OBJECTS))
-include $(BUILD)/vk-objects/gx2_vk_host.d
$(BUILD)/display_test: display_test.cpp $(DISPLAY_TEST_OBJECTS) $(wildcard ../runtime/gx2_vk_*.h) ../runtime/display.h ../runtime/display_controls.h ../runtime/display_gamepad.h ../runtime/pad_profile.h ../runtime/pad_setup.h ../runtime/display_geometry.h ../runtime/runtime.h $(MOD_HEADERS) Makefile
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ display_test.cpp $(DISPLAY_TEST_OBJECTS) $(shell pkg-config --cflags --libs sdl3 vulkan shaderc) -lpthread

$(BUILD)/ucdb_test: ucdb_test.cpp check.h files.h ../runtime/ucdb.cpp ../runtime/ucdb.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ ucdb_test.cpp ../runtime/ucdb.cpp ../runtime/platform_posix.cpp


$(BUILD)/latte_test $(BUILD)/latte_tcl_test: ../runtime/gx2_flat_map.h ../runtime/gx2_texture_tracker.h ../runtime/render_lock.h \
    ../runtime/gx2_page_table.h ../runtime/host_workers.h ../runtime/host_cores.h

$(BUILD)/latte_test: latte_test.cpp ../runtime/latte_cp.cpp ../runtime/latte_cp.h ../runtime/latte_stats.h ../runtime/gx2_frame_stats.h ../runtime/performance.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ latte_test.cpp ../runtime/latte_cp.cpp -lpthread

$(BUILD)/latte_tcl_test: $(MOD_SOURCES) $(MOD_HEADERS) latte_tcl_test.cpp process_stubs.h ../runtime/latte_tcl.cpp ../runtime/latte_cp.cpp ../runtime/latte_capture.cpp ../runtime/latte_capture.h ../runtime/avm.cpp ../runtime/avm.h ../runtime/latte_cp.h ../runtime/latte_render.h ../runtime/latte_stats.h ../runtime/runtime.h ../runtime/kernel.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -DLATTE_TCL_MAX_DEFERRAL_US=100000 -o $@ latte_tcl_test.cpp ../runtime/latte_cp.cpp ../runtime/latte_capture.cpp ../runtime/avm.cpp $(MOD_SOURCES) -lpthread -ldl

$(BUILD)/latte_capture_test: latte_capture_test.cpp ../runtime/latte_capture.cpp ../runtime/latte_capture.h ../runtime/latte_cp.cpp ../runtime/latte_cp.h ../runtime/avm.h ../runtime/runtime.h ../runtime/platform_posix.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ latte_capture_test.cpp ../runtime/latte_capture.cpp ../runtime/latte_cp.cpp ../runtime/platform_posix.cpp -lpthread

RUNTIME := ../runtime

.PHONY: check-fs
check: check-fs
check-fs: $(BUILD)/fs_test
	$(BUILD)/fs_test

FS_TEST_SOURCES = ../runtime/fs.cpp ../runtime/services.cpp ../runtime/nand.cpp ../runtime/ucdb.cpp ../runtime/platform_posix.cpp
$(BUILD)/fs_test: fs_test.cpp check.h process_stubs.h $(FS_TEST_SOURCES) ../runtime/fs.h ../runtime/nand.h ../runtime/ucdb.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ fs_test.cpp $(FS_TEST_SOURCES) -lpthread

.PHONY: check-h264
check: check-h264
check-h264: $(BUILD)/h264_test
	$<

$(BUILD)/h264_test: h264_test.cpp process_stubs.h ../runtime/h264.cpp ../runtime/runtime.h ../runtime/ppc.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ h264_test.cpp ../runtime/h264.cpp $(shell pkg-config --cflags --libs libavcodec libavutil)

.PHONY: check-ndm
check: check-ndm
check-ndm: $(BUILD)/ndm_test
	$(BUILD)/ndm_test

$(BUILD)/ndm_test: ndm_test.cpp process_stubs.h ../runtime/hle_netsvc.cpp ../runtime/ucdb.h ../runtime/net.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ ndm_test.cpp

.PHONY: check-offline
check: check-offline
check-offline: $(BUILD)/offline_test
	$(BUILD)/offline_test

$(BUILD)/offline_test: offline_test.cpp files.h ../runtime/ios_startup.cpp ../runtime/ucdb.cpp ../runtime/ucdb.h ../runtime/ios.h ../runtime/net.h \
                      ../runtime/clock.h ../runtime/fs.h ../runtime/nand.h ../runtime/nand.cpp ../runtime/platform_posix.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $(filter %.cpp,$^) -lpthread

# platform_test.exe builds with a MinGW CXX (scripts/windows.sh) and runs under Wine.
.PHONY: check-platform
check: check-platform
check-platform: $(BUILD)/platform_test
	$<
$(BUILD)/platform_test: platform_test.cpp check.h ../runtime/platform_posix.cpp ../runtime/platform.h ../runtime/net_host.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ platform_test.cpp ../runtime/platform_posix.cpp -lpthread -ldl
$(BUILD)/platform_test.exe: platform_test.cpp check.h ../runtime/platform_win32.cpp ../runtime/platform.h ../runtime/net_host.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ platform_test.cpp ../runtime/platform_win32.cpp -lws2_32 -lpthread

.PHONY: check-package
check: check-package
check-package: $(BUILD)/package_test
	$<
$(BUILD)/package_test: package_test.cpp ../runtime/package.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ package_test.cpp

$(BUILD)/logs_test: logs_test.cpp ../runtime/logs.cpp ../runtime/runtime.h ../runtime/platform.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ logs_test.cpp ../runtime/logs.cpp ../runtime/platform_posix.cpp

$(BUILD)/crash_test: crash_test.cpp ../runtime/crash.cpp ../runtime/runtime.h ../runtime/kernel.h ../runtime/platform.h ../runtime/platform_posix.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ crash_test.cpp ../runtime/crash.cpp ../runtime/platform_posix.cpp -lpthread -ldl

$(BUILD)/clock_test: clock_test.cpp ../runtime/clock.h ../runtime/platform.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ clock_test.cpp

# ppc.h as recompiled code includes it: C, with the flags of recomp.mk.
.PHONY: check-ppc-helpers check-ppc-diff
check: check-ppc-helpers check-ppc-diff
check-ppc-diff: $(BUILD)/ppc_diff_test
	$(BUILD)/ppc_diff_test

PPC_DIFF_GEN_SOURCES = ../Cargo.toml ../src/lib.rs ../src/ppc.rs ../src/emit.rs \
    ../src/analysis.rs ../src/rpx.rs ../src/exception.rs ../src/cemu_patch.rs $(wildcard ../src/cemu_patch/*.rs) \
    ../src/bin/ppc_diff_gen.rs
$(BUILD)/ppc_diff_cases.c: $(PPC_DIFF_GEN_SOURCES)
	mkdir -p $(BUILD)
	cargo run --quiet --manifest-path ../Cargo.toml --bin ppc_diff_gen -- $@

$(BUILD)/ppc_diff_cases.o: $(BUILD)/ppc_diff_cases.c ppc_diff_cases.h ../runtime/ppc.h ../runtime/recomp.mk
	flags="$(FLAGS_NEW)"; \
	test -n "$$flags" || { echo "ppc_diff_test: recomp.mk gave no flags (its error is above)"; exit 1; }; \
	$(CC) $$flags -UPPC_MEM_BASE -DPPC_MEM_BASE='((uintptr_t)g_recomp_mem)' -I. -c -o $@ $<

# The reference changes rounding modes. Negating an FMA before rounding changes its result.
$(BUILD)/ppc_diff_test.o: ppc_diff_test.c ppc_diff_cases.h ../runtime/ppc.h Makefile
	mkdir -p $(BUILD)
	$(CC) -O1 $(DEBUG_FLAGS) -std=gnu2x -ffp-contract=off -frounding-math -Wall -Wextra -I../runtime -I. -c -o $@ $<

$(BUILD)/ppc_diff_test: $(BUILD)/ppc_diff_test.o $(BUILD)/ppc_diff_cases.o
	$(CC) -o $@ $^ -lm

# The same cases through the interpreter for generated code, compiled as host.mk compiles it.
.PHONY: check-ppc-interpreter
check: check-ppc-interpreter
check-ppc-interpreter: $(BUILD)/ppc_interpreter_test
	$<
$(BUILD)/ppc_interpreter_diff.o: ppc_diff_test.c ppc_diff_cases.h ../runtime/ppc.h Makefile
	mkdir -p $(BUILD)
	$(CC) -O1 $(DEBUG_FLAGS) -std=gnu2x -ffp-contract=off -frounding-math -w -DDIFF_INTERPRET -I../runtime -I. -c -o $@ $<
$(BUILD)/ppc_interpreter_test: ppc_interpreter_test.cpp ../runtime/ppc_interpreter.cpp ../runtime/runtime.h $(BUILD)/ppc_interpreter_diff.o $(BUILD)/ppc_diff_cases.o
	$(CXX) $(CXXFLAGS) -O2 -ffp-contract=off -fno-math-errno -frounding-math -I. -o $@ $< $(filter %.o,$^) -lm

# The differential cases compiled with $(2), linked as recomp.mk links a PGO=$(1) bundle, then run.
define PPC_DIFF_PGO
link="$(call RECOMP_PGO_VAR,$(1),PGO_LINK)"; \
case " $$link " in *" -fprofile-$(1) "*) ;; *) echo "check-ppc-diff-pgo: recomp.mk gave no PGO=$(1) flags (its error is above)"; exit 1;; esac; \
$(CC) $(2) -UPPC_MEM_BASE -DPPC_MEM_BASE='((uintptr_t)g_recomp_mem)' -I. -c -o $(BUILD)/pgo/ppc_diff_cases.o $< \
	2>$(BUILD)/pgo/$(1).log || { cat $(BUILD)/pgo/$(1).log; exit 1; }; \
$(CC) $$link -o $(BUILD)/pgo/ppc_diff_test $(BUILD)/ppc_diff_test.o $(BUILD)/pgo/ppc_diff_cases.o -lm && \
$(BUILD)/pgo/ppc_diff_test
endef

# check-ppc-diff for profile-guided builds: instrumented, run, then rebuilt from that profile. -w
# hides a missing or mismatched profile, so the rebuild drops it and makes a missing one an error.
.PHONY: check-ppc-diff-pgo
check: check-ppc-diff-pgo
ifneq ($(findstring clang,$(shell $(CC) --version)),)
check-ppc-diff-pgo:
	@echo "check-ppc-diff-pgo: skipped, PGO builds need GCC"
else
check-ppc-diff-pgo: $(BUILD)/ppc_diff_cases.c $(BUILD)/ppc_diff_test.o ../runtime/recomp.mk
	mkdir -p $(BUILD)/pgo
	rm -f $(BUILD)/pgo/ppc_diff_cases.gcda
	$(call PPC_DIFF_PGO,generate,$(call RECOMP_PGO_VAR,generate,CFLAGS))
	$(call PPC_DIFF_PGO,use,$(filter-out -w,$(call RECOMP_PGO_VAR,use,CFLAGS)) -Werror=missing-profile)
endif

# The test maps guest memory at the default base, so it drops the base FLAGS_NEW gives.
$(BUILD)/ppc_helpers_test: ppc_helpers_test.c ../runtime/ppc.h ../runtime/recomp.mk
	mkdir -p $(BUILD)
	flags="$(FLAGS_NEW)"; \
	test -n "$$flags" || { echo "ppc_helpers_test: recomp.mk gave no flags (its error is above)"; exit 1; }; \
	$(CC) $$flags -UPPC_MEM_BASE -DPPC_GATHER_PIPE=1 -o $@ ppc_helpers_test.c -lm
	$(foreach level,$(OLDER_LEVELS),$(CC) $(call FLAGS_AT,-march=$(level)) -UPPC_MEM_BASE -DPPC_GATHER_PIPE=1 \
		-o $@-$(level) ppc_helpers_test.c -lm && ) true

# Keep the original libm baseline even when the compiler defaults to hardware FMA.
PPC_TEST_ARCH := $(firstword $(subst -, ,$(shell $(CC) -dumpmachine)))
ifeq ($(PPC_TEST_ARCH),x86_64)
OLDER_LEVELS := x86-64 x86-64-v2
else ifeq ($(PPC_TEST_ARCH),aarch64)
OLDER_LEVELS := armv8-a
FLAGS_BASELINE_CPP := -DPPC_ARM64_BASELINE
else
OLDER_LEVELS :=
endif
# One target per level, so that make -j runs them side by side.
PPC_HELPERS_LEVELS := $(addprefix check-ppc-helpers-,$(OLDER_LEVELS))
.PHONY: check-ppc-helpers-default $(PPC_HELPERS_LEVELS)
check-ppc-helpers: check-ppc-helpers-default $(PPC_HELPERS_LEVELS)
check-ppc-helpers-default: $(BUILD)/ppc_helpers_test
	$<
$(PPC_HELPERS_LEVELS): check-ppc-helpers-%: $(BUILD)/ppc_helpers_test
	$<-$*

FLAGS_OLD := -O1 $(addprefix -march=,$(firstword $(OLDER_LEVELS))) -std=gnu2x -fno-strict-aliasing -fwrapv -ffp-contract=off -w -fPIC -fvisibility=hidden -I$(RUNTIME)
FLAGS_NEW = $(shell $(MAKE) -s --no-print-directory -f $(RUNTIME)/recomp.mk CC="$(CC)" RUNTIME=$(RUNTIME) MEM_BASE=0 PGO= --eval='flags:; @echo $$(CFLAGS)' flags)
FLAGS_AT = $(shell $(MAKE) -s --no-print-directory -f $(RUNTIME)/recomp.mk CC="$(CC)" RUNTIME=$(RUNTIME) MEM_BASE=0 MARCH=$(1) PGO= --eval='flags:; @echo $$(CFLAGS)' flags)
RECOMP_PGO_VAR = $(shell $(MAKE) -s --no-print-directory -f $(RUNTIME)/recomp.mk CC="$(CC)" RUNTIME=$(RUNTIME) MEM_BASE=0 PGO=$(1) --eval='flags:; @echo $$($(2))' flags)

.PHONY: check-recomp-flags
check: check-recomp-flags
# Always rebuilt, so a stale binary cannot skip the PLT gate.
check-recomp-flags:
	mkdir -p $(BUILD)
	$(CC) $(FLAGS_OLD) $(FLAGS_BASELINE_CPP) -o $(BUILD)/recomp_flags_old recomp_flags_test.c -lm
	flags="$(FLAGS_NEW)"; \
	test -n "$$flags" || { echo "check-recomp-flags: recomp.mk gave no flags (its error is above)"; exit 1; }; \
	$(CC) $$flags -o $(BUILD)/recomp_flags_new recomp_flags_test.c -lm || exit 1; \
	case "$(PPC_TEST_ARCH):$$flags" in \
	x86_64:*x86-64-v3*|aarch64:*) \
		objdump -d $(BUILD)/recomp_flags_new >$(BUILD)/recomp_flags_new.dis || exit 1; \
		! grep -E '<(fma|nearbyint|sqrt)@plt>' $(BUILD)/recomp_flags_new.dis || exit 1;; \
	*) echo "check-recomp-flags: PLT gate skipped for $(PPC_TEST_ARCH) with $$flags";; \
	esac
	$(BUILD)/recomp_flags_old >$(BUILD)/recomp_flags_old.out
	$(BUILD)/recomp_flags_new >$(BUILD)/recomp_flags_new.out
	cmp $(BUILD)/recomp_flags_old.out $(BUILD)/recomp_flags_new.out
	$(foreach level,$(OLDER_LEVELS),$(CC) $(call FLAGS_AT,-march=$(level)) -o $(BUILD)/recomp_flags_$(level) recomp_flags_test.c -lm && \
		$(BUILD)/recomp_flags_$(level) | cmp - $(BUILD)/recomp_flags_old.out && ) true

# Scope 4: draw address lookups (latte_render.cpp), a case of gx2_vk_raster_test.
.PHONY: check-draw-lookups
check-vulkan: check-draw-lookups
check-draw-lookups: $(BUILD)/gx2_vk_raster_test
	RECOMP_VK_VALIDATION=1 $< draw-address-lookups

# Vulkan resources and device tests.
.PHONY: check-vulkan-resources
check-vulkan: check-vulkan-resources
check-vulkan-resources: $(BUILD)/gx2_vk_raster_test
	$< hardware-profile
	RECOMP_VK_VALIDATION=1 $< depth-clear-faults
	RECOMP_VK_VALIDATION=1 $< depth-clear-baseline
	RECOMP_VK_VALIDATION=1 $< depth-clear-baseline-overlap
	RECOMP_VK_VALIDATION=1 $< depth-clear-submission-order
	RECOMP_VK_VALIDATION=1 $< depth-copy-shared-page
	RECOMP_VK_VALIDATION=1 $< geometry-rewrites
	RECOMP_VK_VALIDATION=1 $< geometry-tracking
	RECOMP_VK_VALIDATION=1 RECOMP_WRITE_TRACKER=async $< geometry-tracking
	RECOMP_VK_VALIDATION=1 $< geometry-key-hash
	RECOMP_VK_VALIDATION=1 $< depth-allocation-failure

.PHONY: check-hash
check: check-hash
check-hash: $(BUILD)/hash_test $(BUILD)/gx2_page_table_test
	$(BUILD)/hash_test
	$(BUILD)/gx2_page_table_test

$(BUILD)/gx2_page_table_test: gx2_page_table_test.cpp ../runtime/gx2_flat_map.h ../runtime/gx2_frame_arena.h ../runtime/gx2_page_table.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $<

.PHONY: check-surface
check: check-surface
check-surface: $(BUILD)/surface_test $(BUILD)/surface_test_tsan $(BUILD)/gx2_hle_test $(BUILD)/render_lock_test $(BUILD)/render_lock_test_tsan
	$(BUILD)/gx2_hle_test
	$(BUILD)/render_lock_test
	TSAN_OPTIONS=halt_on_error=1 $(BUILD)/render_lock_test_tsan
	RECOMP_HOST_WORKERS=0 $(BUILD)/surface_test > $(BUILD)/surface_serial.txt
	RECOMP_HOST_WORKERS=4 $(BUILD)/surface_test > $(BUILD)/surface_workers.txt
	cmp $(BUILD)/surface_serial.txt $(BUILD)/surface_workers.txt
	RECOMP_HOST_WORKERS=4 TSAN_OPTIONS=halt_on_error=1 $(BUILD)/surface_test_tsan > /dev/null

.PHONY: check-host-workers
check: check-host-workers
check-host-workers: $(BUILD)/host_workers_test $(BUILD)/host_workers_test_tsan
	$(BUILD)/host_workers_test
	TSAN_OPTIONS=halt_on_error=1 $(BUILD)/host_workers_test_tsan

$(BUILD)/host_workers_test: host_workers_test.cpp ../runtime/host_workers.h ../runtime/host_cores.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ host_workers_test.cpp -lpthread
$(BUILD)/host_workers_test_tsan: host_workers_test.cpp ../runtime/host_workers.h ../runtime/host_cores.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ host_workers_test.cpp -lpthread

SURFACE_TEST_DEPS := surface_test.cpp console_tiling.h ../runtime/gx2_surface.cpp ../runtime/gx2.h ../runtime/host_workers.h ../runtime/host_cores.h
$(BUILD)/surface_test: $(SURFACE_TEST_DEPS)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ surface_test.cpp ../runtime/gx2_surface.cpp -lpthread
$(BUILD)/surface_test_tsan: $(SURFACE_TEST_DEPS)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ surface_test.cpp ../runtime/gx2_surface.cpp -lpthread
$(BUILD)/render_lock_test: render_lock_test.cpp ../runtime/render_lock.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ render_lock_test.cpp -lpthread
$(BUILD)/render_lock_test_tsan: render_lock_test.cpp ../runtime/render_lock.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ render_lock_test.cpp -lpthread
$(BUILD)/gx2_hle_test: gx2_hle_test.cpp process_stubs.h ../runtime/gx2.cpp ../runtime/gx2_surface.cpp ../runtime/gx2.h ../runtime/gx2_fetch.h ../runtime/runtime.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags sdl3 vulkan) -o $@ gx2_hle_test.cpp ../runtime/gx2.cpp ../runtime/gx2_surface.cpp -lpthread

.PHONY: check-shot-diff check-render-gate check-compare-vtx check-clean-stale check-spike check-bench check-guard-tool check-behavior check-skip-host check-host-header check-setup check-backend check-shell
check: check-shot-diff check-render-gate check-compare-vtx check-clean-stale check-spike check-bench check-guard-tool check-behavior check-skip-host check-host-header check-setup check-backend check-shell
.PHONY: check-changed-select
check: check-changed-select
check-changed-select:
	python3 check_changed_test.py
check-skip-host:
	python3 skip_host_test.py
check-host-header:
	python3 host_header_test.py
check-setup:
	python3 setup_test.py
check-backend:
	python3 backend_test.py
check-shell:
	python3 shell_test.py
check-shot-diff:
	python3 shot_diff_test.py
check-render-gate:
	python3 render_gate_test.py
	python3 conformance/regression_test.py
	python3 conformance/functional_test.py
	python3 conformance/downstream_test.py
	python3 conformance/depth_use_test.py
	python3 conformance/texture_use_test.py
	python3 conformance/functional_report_test.py
check-compare-vtx:
	python3 compare_vtx_test.py
check-behavior:
	python3 behavior/compare_test.py
check-clean-stale:
	python3 clean_stale_test.py
check-spike:
	python3 spike_test.py
check-bench:
	python3 bench_test.py
	python3 bench_monitor_test.py
check-guard-tool:
	python3 guard_tool_test.py

$(BUILD)/hash_test: hash_test.cpp ../runtime/gx2_texture_tracker.h ../runtime/render_lock.h ../runtime/gx2_page_table.h ../runtime/runtime.h ../runtime/host_workers.h ../runtime/host_cores.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ hash_test.cpp -lpthread

# Latte conformance (conformance/README.md): runs the generated suites on the host and compares them
# bit for bit with console results from homebrew/gx2_conformance.rpx. Skips without results.
# CONFORMANCE_DRIVERS lists NAME or NAME=ICD_JSON entries; empty uses the default Vulkan device.
CONFORMANCE_RESULTS ?= $(BUILD)/conformance/console
CONFORMANCE_DRIVERS ?=
CONFORMANCE_REPORT ?= $(BUILD)/conformance/alu_report.md
CONFORMANCE_TEX_REPORT ?= $(BUILD)/conformance/tex_report.md
CONFORMANCE_VTX_REPORT ?= $(BUILD)/conformance/vtx_report.md
.PHONY: check-conformance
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

.PHONY: check-asan
check: check-asan
ASAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
check-asan: check-shader-files $(BUILD)/mods_test_asan $(BUILD)/gx2_page_table_test_asan $(BUILD)/surface_test_asan $(BUILD)/latte_test_asan
	$(BUILD)/mods_test_asan
	$(BUILD)/gx2_page_table_test_asan
	RECOMP_HOST_WORKERS=0 $(BUILD)/surface_test_asan > /dev/null
	$(BUILD)/latte_test_asan
$(BUILD)/mods_test_asan: mods_test.cpp $(MOD_SOURCES) $(MOD_HEADERS) $(BUILD)/test_mod_plugin.so
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(ASAN_FLAGS) -o $@ mods_test.cpp $(MOD_SOURCES) -lpthread -ldl
$(BUILD)/gx2_page_table_test_asan: gx2_page_table_test.cpp ../runtime/gx2_flat_map.h ../runtime/gx2_frame_arena.h ../runtime/gx2_page_table.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(ASAN_FLAGS) -o $@ gx2_page_table_test.cpp
$(BUILD)/surface_test_asan: $(SURFACE_TEST_DEPS)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(ASAN_FLAGS) -o $@ surface_test.cpp ../runtime/gx2_surface.cpp -lpthread
$(BUILD)/latte_test_asan: latte_test.cpp ../runtime/latte_cp.cpp ../runtime/latte_cp.h ../runtime/latte_stats.h ../runtime/gx2_frame_stats.h ../runtime/performance.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(ASAN_FLAGS) -o $@ latte_test.cpp ../runtime/latte_cp.cpp -lpthread

.PHONY: check-ppc-diff-llvm check-recompiler-extra
check-recompiler-extra: check-ppc-interpreter
ifneq ($(filter Linux-x86_64 Linux-aarch64,$(shell uname -s)-$(PPC_TEST_ARCH)),)
check: check-ppc-diff-llvm
check-recompiler-extra: check-ppc-diff-llvm
endif
check-ppc-diff-llvm: $(BUILD)/ppc_diff_test.o
	@command -v clang >/dev/null || { echo "error: clang is required for check-ppc-diff-llvm" >&2; exit 1; }
	mkdir -p $(BUILD)
	cargo run --quiet --manifest-path ../Cargo.toml --bin ppc_diff_gen -- $(BUILD)/mixed.c $(BUILD)/mixed.ll
ifeq ($(PPC_TEST_ARCH),aarch64)
	sed -e '/^@arm64 = /s/false/true/' -e 's/"target-features"="-vzeroupper"//' $(BUILD)/mixed.ll | \
		clang -O2 $(filter -march=%,$(FLAGS_NEW)) -Wno-override-module -x ir -c - -o $(BUILD)/mixed_ir.o
else
	clang -O2 $(filter -march=%,$(FLAGS_NEW)) -Wno-override-module -x ir -c $(BUILD)/mixed.ll -o $(BUILD)/mixed_ir.o
endif
	$(CC) $(FLAGS_NEW) -UPPC_MEM_BASE -DPPC_MEM_BASE='((uintptr_t)g_recomp_mem)' -I. -c $(BUILD)/mixed.c -o $(BUILD)/mixed.o
	$(CC) -o $(BUILD)/ppc_diff_llvm $< $(BUILD)/mixed.o $(BUILD)/mixed_ir.o -lm
	$(BUILD)/ppc_diff_llvm
	cargo test --quiet --manifest-path ../Cargo.toml --lib llvm_edges -- --ignored

# Micro-benchmarks (bench/run_microbench.py). run_microbench.py skips gpu if no Vulkan device is present (exit 77);
# check-microbench-gpu is part of check-vulkan, where a Vulkan device is mandatory and exit 77 fails.
.PHONY: check-microbench check-microbench-gpu bench-cpu bench-cpu-llvm bench-sched bench-gpu bench-vk-native
BENCH_CXXFLAGS = $(CXXFLAGS) -O2 -fno-strict-aliasing -ffp-contract=off -I.
check: check-microbench
check-microbench: bench-cpu bench-sched
	python3 bench/microbench_test.py $(BUILD)/bench
check-vulkan: check-microbench-gpu
check-microbench-gpu: bench-gpu
	$(BUILD)/bench/gpu_bench --quick
bench-cpu: $(BUILD)/bench/cpu_bench $(BUILD)/bench/bench_kernels
bench-cpu-llvm: $(BUILD)/bench/cpu_bench_llvm
bench-sched: $(BUILD)/bench/sched_bench
bench-gpu: $(BUILD)/bench/gpu_bench
bench-vk-native: $(BUILD)/bench/vk_native_bench

$(BUILD)/bench/bench_kernels: bench/bench_kernels.rs $(wildcard ../src/*.rs ../src/*/*.rs ../src/cemu_patch/encodings.txt ../src/llvm_*.ll) ../Cargo.toml ../Cargo.lock
	mkdir -p $(@D)
	cargo build --quiet --locked --manifest-path ../Cargo.toml --example bench_kernels --message-format=json-render-diagnostics | \
	    python3 -c 'import json, shutil, sys; shutil.copy(*[json.loads(l)["executable"] for l in sys.stdin if "\"executable\":\"" in l], sys.argv[1])' $@
$(BUILD)/bench/kernels.c: $(BUILD)/bench/bench_kernels
	$< $@
$(BUILD)/bench/kernels_llvm.c: $(BUILD)/bench/bench_kernels
	$< $@ $(BUILD)/bench/kernels_llvm.ll
$(BUILD)/bench/%.o: $(BUILD)/bench/%.c bench/cpu_bundle.h ../runtime/ppc.h ../runtime/llvm_bridge.h ../runtime/recomp.mk
	flags="$(FLAGS_NEW)"; \
	test -n "$$flags" || { echo "bench: recomp.mk gave no flags (its error is above)"; exit 1; }; \
	$(CC) $$flags -UPPC_MEM_BASE -Ibench -c -o $@ $<
$(BUILD)/bench/kernels_ir.o: $(BUILD)/bench/kernels_llvm.c
	clang -O2 $(filter -march=%,$(FLAGS_NEW)) -Wno-override-module -x ir -c -o $@ $(BUILD)/bench/kernels_llvm.ll
$(BUILD)/bench/cpu_bench.o: bench/cpu_bench.cpp bench/bench.h ../runtime/ppc.h
	mkdir -p $(@D)
	$(CXX) $(BENCH_CXXFLAGS) -c -o $@ $<
$(BUILD)/bench/cpu_bench: $(BUILD)/bench/cpu_bench.o $(BUILD)/bench/kernels.o
	$(CXX) -o $@ $^ -lm
$(BUILD)/bench/cpu_bench_llvm: $(BUILD)/bench/cpu_bench.o $(BUILD)/bench/kernels_llvm.o $(BUILD)/bench/kernels_ir.o
	$(CXX) -o $@ $^ -lm
$(BUILD)/bench/sched_bench: bench/sched_bench.cpp bench/bench.h process_stubs.h ../runtime/threads.cpp ../runtime/contexts.cpp ../runtime/platform_posix.cpp ../runtime/kernel.h ../runtime/runtime.h ../runtime/clock.h ../runtime/ppc.h
	mkdir -p $(@D)
	$(CXX) $(BENCH_CXXFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $< ../runtime/platform_posix.cpp -lpthread

# The renderer as host.mk optimizes it, not as the tests do.
BENCH_VK_OBJECTS = $(patsubst ../runtime/%.cpp,$(BUILD)/bench/vk/%.o,$(VULKAN_RENDERER_SOURCES))
$(BUILD)/bench/vk/%.o: ../runtime/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(BENCH_CXXFLAGS) $(VK_RASTER_CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/bench/vk/gx2_vk_prewarm.o: VK_RASTER_CFLAGS += -DGX2_EMITTER_ID='"bench"'
$(BUILD)/bench/gpu_bench.o: bench/gpu_bench.cpp
	@mkdir -p $(@D)
	$(CXX) $(BENCH_CXXFLAGS) -Wno-unused-function -Wno-unused-variable $(VK_RASTER_CFLAGS) $(VK_PIPELINE_TEST_CPPFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/bench/gpu_bench: $(BUILD)/bench/gpu_bench.o $(BENCH_VK_OBJECTS)
	$(CXX) $(VK_PIPELINE_TEST_LDFLAGS) -o $@ $^ $(shell pkg-config --libs sdl3 vulkan shaderc zlib) -lpthread
# The frames of homebrew/gx2_bench.c in plain Vulkan.
$(BUILD)/bench/vk_native_bench.o: bench/vk_native_bench.cpp
	@mkdir -p $(@D)
	$(CXX) $(BENCH_CXXFLAGS) $(VK_RASTER_CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/bench/vk_native_bench: $(BUILD)/bench/vk_native_bench.o $(patsubst ../runtime/%.cpp,$(BUILD)/bench/vk/%.o,$(VULKAN_SOURCES) $(SHADER_SOURCES))
	$(CXX) -o $@ $^ $(shell pkg-config --libs sdl3 vulkan shaderc zlib) -lpthread
-include $(BENCH_VK_OBJECTS:.o=.d) $(BUILD)/bench/gpu_bench.d $(BUILD)/bench/vk_native_bench.d
