# A word that the shell takes as it is.
shell_quote = '$(subst ','\'',$(1))'

# The generator links the renderer's shader objects. Only run it on a matching Linux host.
TEXEL_TARGET := $(or $(TARGET_MACHINE),$(shell $(CXX) -dumpmachine))
ifneq ($(findstring linux,$(TEXEL_TARGET)),)
ifeq ($(shell uname -sm),Linux $(firstword $(subst -, ,$(TEXEL_TARGET))))
TEXEL_MK := $(lastword $(MAKEFILE_LIST))
TEXEL_DIR := $(dir $(TEXEL_MK))
TEXEL_GENERATOR := $(TEXEL_OBJDIR)/compile-texel-shaders
TEXEL_SPV := $(TEXEL_OBJDIR)/gx2_texel_spv.inc

$(TEXEL_GENERATOR): $(TEXEL_DIR)../scripts/compile-texel-shaders.cpp $(TEXEL_DIR)gx2_vk_texel_shaders.h \
                    $(TEXEL_OBJDIR)/gx2_shader.o $(TEXEL_OBJDIR)/gx2_shader_vk.o $(TEXEL_MK)
	$(CXX) $(CXXFLAGS) -o $(call shell_quote,$@) $(foreach file,$(filter %.cpp %.o,$^),$(call shell_quote,$(file))) $(shell pkg-config --libs shaderc libcrypto)

$(TEXEL_SPV): $(TEXEL_GENERATOR)
	$(call shell_quote,$<) >$(call shell_quote,$@.tmp) && mv $(call shell_quote,$@.tmp) $(call shell_quote,$@)

$(TEXEL_OBJDIR)/gx2_vk_texel.o: $(TEXEL_SPV)
$(TEXEL_OBJDIR)/gx2_vk_texel.o: private CXXFLAGS += -DGX2_PRECOMPILED_TEXELS $(call shell_quote,-I$(TEXEL_OBJDIR))
endif
endif
