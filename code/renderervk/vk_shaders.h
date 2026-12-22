/*
 * vk_shaders.h -- SPIR-V for every program renderervk uses.
 *
 * Compiled at build time from the GLSL in glsl/ by glsl/build_shaders.py, into a
 * generated C file that is never committed.
 *
 * Each entry is one program: a vertex and fragment module linked together, so
 * varyings, the default uniform block ("Uniforms", set 0 binding 0) and sampler
 * bindings agree across both stages. Attributes are at their ATTR_INDEX_*
 * locations. Debug names are kept: uniform block members, samplers and inputs are
 * found by their GLSL names.
 *
 * Lookup key: family + config + defines.
 *
 *   family   the name GLSL_InitGPUShaders passes to GLSL_InitGPUShader
 *            ("generic", "lightall", "depthBlur", ...). "shadowmask" is not built.
 *   config   "classic" or "pbr", the shader configuration.
 *   defines  the normalized define set, built as follows:
 *              1. Take the define text the program would get in renderergl2:
 *                 the extra string passed to GLSL_InitGPUShader, followed by the
 *                 lines GLSL_GetShaderHeader adds from the configuration
 *                 ("#define USE_PBR\n" when r_pbr is set, then
 *                 "#define ROUGHNESS_MIPS float(N)\n" when r_cubeMapping is set).
 *                 The header's fixed lines (#version, the stage macros, M_PI,
 *                 the DGEN_/TCGEN_/CGEN_/AGEN_ constants, r_FBufScale, #line)
 *                 are not part of it.
 *              2. Split it into lines at '\n'.
 *              3. Trim leading and trailing spaces, tabs, '\r' and '\n' from each line.
 *              4. Drop empty lines. Duplicate lines are kept.
 *              5. Sort the lines in ascending strcmp() order.
 *              6. Join them with '\n', with no trailing '\n'. No defines gives "".
 *
 * vk_shaderBinaries[] is sorted by family, then config, then defines, each in
 * strcmp() order, and no two entries have the same key. vsSize and fsSize are in
 * bytes, ready for VkShaderModuleCreateInfo.codeSize.
 *
 * vk_shaderConstants[] holds the tr_local.h enum values baked into the SPIR-V
 * (the header's DGEN_/TCGEN_/CGEN_/AGEN_ constants and the ATTR_INDEX_*
 * attribute locations). Check them against the enums at startup: a mismatch
 * means the generated file is stale.
 */
#ifndef VK_SHADERS_H
#define VK_SHADERS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char*     family;
    const char*     config;
    const char*     defines;
    const uint32_t* vs;
    size_t          vsSize;
    const uint32_t* fs;
    size_t          fsSize;
} vkShaderBinary_t;

extern const vkShaderBinary_t vk_shaderBinaries[];
extern const int vk_numShaderBinaries;

typedef struct {
    const char* name;
    int         value;
} vkShaderConstant_t;

extern const vkShaderConstant_t vk_shaderConstants[];
extern const int vk_numShaderConstants;

/* The cvars each configuration was built for, which the renderer pins (R_PinShaderConfig). */
typedef struct {
    const char* config;  /* "classic" or "pbr" */
    const char* cvar;
    const char* value;
} vkShaderConfigCvar_t;

extern const vkShaderConfigCvar_t vk_shaderConfigCvars[];
extern const int                  vk_numShaderConfigCvars;

#endif
