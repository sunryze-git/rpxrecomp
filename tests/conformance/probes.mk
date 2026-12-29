# make -C tests -f Makefile -f conformance/probes.mk float-probe
.PHONY: float-probe
float-probe: $(BUILD)/gx2_float_probe

.PHONY: format-probe
format-probe: $(BUILD)/gx2_format_probe

.PHONY: draw-probe
draw-probe: $(BUILD)/gx2_draw_probe

$(BUILD)/gx2_draw_probe: conformance/native_draws.cpp conformance/native_device.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $< $(shell pkg-config --cflags --libs vulkan shaderc)

$(BUILD)/gx2_format_probe: conformance/native_formats.cpp conformance/native_device.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $< $(shell pkg-config --cflags --libs vulkan shaderc)

$(BUILD)/gx2_float_probe: conformance/float_modes.cpp $(BUILD)/vk-objects/latte_gpu_test.o \
                         $(BUILD)/vk-objects/latte_cache_test.o $(VK_RASTER_OBJECTS)
	$(CXX) $(CXXFLAGS) $(VK_RASTER_CFLAGS) $(VK_PIPELINE_TEST_LDFLAGS) -Wl,--wrap=vkCreateShaderModule \
	    -o $@ $^ $(shell pkg-config --libs $(VK_RASTER_PACKAGES)) -lpthread
