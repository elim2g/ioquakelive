#
# renderervk shaders: glsl/*.glsl -> SPIR-V -> a generated C file in the build
# directory, linked into the vulkan renderer. Included by the top-level Makefile
# once Q3RVKOBJ and the DO_* macros are defined.
#
# Needs Python 3 and glslangValidator (Vulkan SDK or a glslang package).
# Override with PYTHON=... and GLSLANG=... (default: $VULKAN_SDK/bin, then PATH).
#

PYTHON  ?= python3
GLSLANG ?=

RVK_SHADER_SCRIPT = $(RVKDIR)/glsl/build_shaders.py
RVK_SHADER_C      = $(B)/renderervk/vk_shaders_spv.c
RVK_SHADER_INPUTS = $(RVK_SHADER_SCRIPT) $(wildcard $(RVKDIR)/glsl/*.glsl) \
                    $(RVKDIR)/tr_local.h $(RVKDIR)/vk_shaders.h

Q3RVKOBJ += $(B)/renderervk/vk_shaders_spv.o

# Make decides when to rebuild, so the script's own up-to-date check is bypassed.
$(RVK_SHADER_C): $(RVK_SHADER_INPUTS)
	$(echo_cmd) "GLSL_SPV $@"
	$(Q)$(PYTHON) $(RVK_SHADER_SCRIPT) --quiet --force --out $@ $(if $(GLSLANG),--glslang "$(GLSLANG)")

$(B)/renderervk/vk_shaders_spv.o: $(RVK_SHADER_C)
	$(echo_cmd) "RVK_CC $<"
	$(Q)$(CC) $(SHLIBCFLAGS) $(CFLAGS) -I$(RVKDIR) $(OPTIMIZE) -o $@ -c $<

clean2: clean-rvk-shaders

clean-rvk-shaders:
	@rm -rf $(RVK_SHADER_C) $(RVK_SHADER_C).work

.PHONY: clean-rvk-shaders
