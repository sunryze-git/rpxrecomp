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

$(BUILD)/gx2_float_probe: $(call vk,conformance/float_modes) $(RASTER_TEST)
	$(LINK)
$(BUILD)/gx2_float_probe: private LIBS += $(PIPELINE_WRAPS) -Wl,--wrap=vkCreateShaderModule $(VK_LIBS)
