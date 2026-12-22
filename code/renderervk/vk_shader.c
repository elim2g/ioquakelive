/*
 * vk_shader.c -- GLSL programs: SPIR-V built at compile time, looked up by
 * family and define set, reflected to reproduce GL's by-name uniform model.
 *
 * Each program owns a CPU copy of its std140 uniform block. GLSL_SetUniform*
 * write into it; vk_state.c uploads it to the frame ring only when it changed.
 * Samplers are bound to texture units by GLSL_SetUniformInt, as in GL.
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_shaders.h"
#include "vk_spirv.h"
#include "vk_program.h"

vkProgram_t vk_programs[VK_MAX_PROGRAMS];



/* The define set a program was built with, normalized as vk_shaders.h describes. */
static void vk_normalize_defines(const char* in_defines, char* out_key, int in_size) {
    const char* lines[128];
    int         lengths[128];
    int         numLines = 0;
    const char* p = in_defines;
    int         i, j;

    while (p && *p && numLines < VK_ARRAY_LEN(lines)) {
        const char* end = strchr(p, '\n');
        const char* start = p;
        int         len;

        if (!end) {
            end = p + strlen(p);
        }

        while (start < end && (*start == ' ' || *start == '\t' || *start == '\r')) {
            start++;
        }
        len = (int)(end - start);
        while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t' || start[len - 1] == '\r')) {
            len--;
        }

        if (len > 0) {
            lines[numLines]   = start;
            lengths[numLines] = len;
            numLines++;
        }

        p = *end ? end + 1 : end;
    }

    // insertion sort; byte-wise, a shorter line before any line it prefixes
    for (i = 1; i < numLines; i++) {
        const char* line = lines[i];
        int         len = lengths[i];

        for (j = i - 1; j >= 0; j--) {
            int cmp = memcmp(lines[j], line, MIN(lengths[j], len));

            if (cmp < 0 || (cmp == 0 && lengths[j] <= len)) {
                break;
            }
            lines[j + 1]   = lines[j];
            lengths[j + 1] = lengths[j];
        }
        lines[j + 1]   = line;
        lengths[j + 1] = len;
    }

    out_key[0] = 0;
    for (i = 0; i < numLines; i++) {
        int used = (int)strlen(out_key);

        if (used + lengths[i] + 2 >= in_size) {
            ri.Error(ERR_FATAL, "Vulkan: shader define set too long");
        }
        if (i) {
            out_key[used++] = '\n';
        }
        Com_Memcpy(out_key + used, lines[i], lengths[i]);
        out_key[used + lengths[i]] = 0;
    }
}



#define VK_MAX_SHADER_BINARIES 1024

static byte s_requested[VK_MAX_SHADER_BINARIES];  // asked for since the last coverage check



static const char* vk_shader_config(void) {
    return r_pbr->integer ? "pbr" : "classic";
}



static const vkShaderBinary_t* vk_find_binary(const char* in_family, const char* in_key) {
    const char* config = vk_shader_config();
    int         i;

    for (i = 0; i < vk_numShaderBinaries; i++) {
        const vkShaderBinary_t* binary = &vk_shaderBinaries[i];

        if (!strcmp(binary->family, in_family) && !strcmp(binary->config, config) && !strcmp(binary->defines, in_key)) {
            if (i < VK_MAX_SHADER_BINARIES) {
                s_requested[i] = 1;
            }
            return binary;
        }
    }

    return NULL;
}



/*
 * Every program built for the active configuration should have been asked
 * for by GLSL_InitGPUShaders. One that wasn't means build_shaders.py no
 * longer enumerates what the C code requests; the opposite drift already
 * fails in vk_program_create.
 */
void vk_shader_check_coverage(void) {
    const char* config = vk_shader_config();
    int         i, missed = 0;

    for (i = 0; i < vk_numShaderBinaries && i < VK_MAX_SHADER_BINARIES; i++) {
        if (!s_requested[i] && !strcmp(vk_shaderBinaries[i].config, config)) {
            if (missed++ < 4) {
                ri.Printf(PRINT_WARNING, "Vulkan: shader \"%s\" [%s] was built but never requested; glsl/build_shaders.py is out of step with tr_glsl.c\n", vk_shaderBinaries[i].family, config);
            }
        }
    }
    if (missed > 4) {
        ri.Printf(PRINT_WARNING, "Vulkan: ...and %d more\n", missed - 4);
    }

    Com_Memset(s_requested, 0, sizeof(s_requested));
}



static VkShaderModule vk_create_module(const uint32_t* in_code, size_t in_size) {
    VkShaderModuleCreateInfo info = {0};
    VkShaderModule           module;

    info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = in_size;
    info.pCode    = in_code;
    VK_CHECK(vkCreateShaderModule(vk.device, &info, NULL, &module));

    return module;
}



/* Forgets which GL uniform maps to which block member or sampler, until they are bound again. */
static void vk_program_unbind_uniforms(vkProgram_t* io_program) {
    int u;

    for (u = 0; u < UNIFORM_COUNT; u++) {
        io_program->uniformMember[u]  = -1;
        io_program->uniformSampler[u] = -1;
    }
}



/* Adds one stage's samplers to the program, merging those both stages use. */
static void vk_program_add_samplers(vkProgram_t* io_program, const vkSpirvReflection_t* in_refl, VkShaderStageFlags in_stage) {
    uint32_t i, j;

    for (i = 0; i < in_refl->numSamplers; i++) {
        const vkSpirvSampler_t* src = &in_refl->samplers[i];
        vkProgramSampler_t*     dst = NULL;

        if (src->kind != VK_SPIRV_SAMPLER_COMBINED || src->arraySize) {
            ri.Error(ERR_FATAL, "Vulkan: program %s: unsupported sampler %s", io_program->name, src->name);
        }

        for (j = 0; j < io_program->numSamplers; j++) {
            if (!strcmp(io_program->samplers[j].name, src->name)) {
                dst = &io_program->samplers[j];
                break;
            }
        }

        if (!dst) {
            if (io_program->numSamplers == VK_PROGRAM_MAX_SAMPLERS) {
                ri.Error(ERR_FATAL, "Vulkan: program %s: too many samplers", io_program->name);
            }
            dst = &io_program->samplers[io_program->numSamplers++];
            Q_strncpyz(dst->name, src->name, sizeof(dst->name));
            dst->binding = src->binding;
            dst->cube    = src->dim == VK_SPIRV_DIM_CUBE;
            dst->shadow  = src->depth;
            dst->tmu     = 0;
        } else if (dst->binding != src->binding) {
            ri.Error(ERR_FATAL, "Vulkan: program %s: sampler %s has different bindings per stage", io_program->name, src->name);
        }

        dst->stages |= in_stage;
    }
}



static void vk_program_create_layout(vkProgram_t* io_program) {
    VkDescriptorSetLayoutBinding    bindings[VK_PROGRAM_MAX_SAMPLERS + 1];
    VkDescriptorSetLayoutCreateInfo setInfo = {0};
    VkPipelineLayoutCreateInfo      layoutInfo = {0};
    uint32_t                        numBindings = 0;
    uint32_t                        i;

    Com_Memset(bindings, 0, sizeof(bindings));

    if (io_program->blockSize) {
        bindings[numBindings].binding         = io_program->blockBinding;
        bindings[numBindings].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[numBindings].descriptorCount = 1;
        bindings[numBindings].stageFlags      = io_program->blockStages;
        numBindings++;
    }

    for (i = 0; i < io_program->numSamplers; i++) {
        bindings[numBindings].binding         = io_program->samplers[i].binding;
        bindings[numBindings].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[numBindings].descriptorCount = 1;
        bindings[numBindings].stageFlags      = io_program->samplers[i].stages;
        numBindings++;
    }

    setInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    setInfo.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    setInfo.bindingCount = numBindings;
    setInfo.pBindings    = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.device, &setInfo, NULL, &io_program->setLayout));

    layoutInfo.sType          = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts    = &io_program->setLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.device, &layoutInfo, NULL, &io_program->layout));
}



/*
 * Creates the program renderergl2 would have compiled from in_defines (its
 * permutation and configuration #defines). The SPIR-V must have been built;
 * a missing combination is a build/runtime mismatch and fatal.
 */
qboolean vk_program_create(shaderProgram_t* io_program, const char* in_name, const char* in_defines, uint32_t in_attribs) {
    static vkSpirvReflection_t vsRefl, fsRefl;  // large; renderer init is single-threaded
    const vkShaderBinary_t*    binary;
    vkProgram_t*               program = NULL;
    char                       key[2048];
    char                       error[256];
    uint32_t                   i;
    int                        index;

    vk_normalize_defines(in_defines, key, sizeof(key));
    binary = vk_find_binary(in_name, key);
    if (!binary) {
        ri.Printf(PRINT_WARNING, "Vulkan: no SPIR-V for shader \"%s\" with defines:\n%s\n", in_name, key[0] ? key : "(none)");
        return qfalse;
    }

    // the same program again after a map change: keep its modules, layout and pipelines
    for (index = 1; index < VK_MAX_PROGRAMS; index++) {
        program = &vk_programs[index];
        if (program->inUse && !program->bound && program->binary == binary) {
            Com_Memset(program->block, 0, program->blockSize);
            for (i = 0; i < program->numSamplers; i++) {
                program->samplers[i].tmu = 0;
            }
            vk_program_unbind_uniforms(program);
            program->dirty         = qtrue;
            program->samplersDirty = qtrue;
            program->bound         = qtrue;

            Q_strncpyz(io_program->name, in_name, sizeof(io_program->name));
            io_program->program = index;
            io_program->attribs = in_attribs;
            return qtrue;
        }
    }

    program = NULL;
    for (index = 1; index < VK_MAX_PROGRAMS; index++) {
        if (!vk_programs[index].inUse) {
            program = &vk_programs[index];
            break;
        }
    }
    if (!program) {
        ri.Error(ERR_FATAL, "Vulkan: out of program slots");
    }

    Com_Memset(program, 0, sizeof(*program));
    program->inUse  = qtrue;
    program->bound  = qtrue;
    program->binary = binary;
    Q_strncpyz(program->name, in_name, sizeof(program->name));

    if (!vk_spirv_reflect(binary->vs, binary->vsSize / 4, &vsRefl, error, sizeof(error)) || !vk_spirv_reflect(binary->fs, binary->fsSize / 4, &fsRefl, error, sizeof(error))) {
        ri.Error(ERR_FATAL, "Vulkan: shader %s: %s", in_name, error);
    }

    // the build script checked both stages agree on the block; take whichever has it
    if (vsRefl.hasBlock || fsRefl.hasBlock) {
        const vkSpirvReflection_t* refl = vsRefl.hasBlock ? &vsRefl : &fsRefl;

        program->blockBinding = refl->blockBinding;
        program->blockSize    = (refl->blockSize + 15) & ~15u;
        program->blockStages  = (vsRefl.hasBlock ? VK_SHADER_STAGE_VERTEX_BIT : 0) | (fsRefl.hasBlock ? VK_SHADER_STAGE_FRAGMENT_BIT : 0);
        program->numMembers   = refl->numMembers;
        for (i = 0; i < refl->numMembers; i++) {
            Q_strncpyz(program->members[i].name, refl->members[i].name, sizeof(program->members[i].name));
            program->members[i].offset = refl->members[i].offset;
            program->members[i].size   = refl->members[i].size;
            program->members[i].stride = refl->members[i].arrayStride;
        }
        program->block = ri.Malloc(program->blockSize);
        Com_Memset(program->block, 0, program->blockSize);
    }

    vk_program_add_samplers(program, &vsRefl, VK_SHADER_STAGE_VERTEX_BIT);
    vk_program_add_samplers(program, &fsRefl, VK_SHADER_STAGE_FRAGMENT_BIT);

    for (i = 0; i < vsRefl.numInputs; i++) {
        program->attribMask |= 1u << vsRefl.inputs[i].location;
    }

    vk_program_unbind_uniforms(program);

    program->vs = vk_create_module(binary->vs, binary->vsSize);
    program->fs = vk_create_module(binary->fs, binary->fsSize);
    vk_program_create_layout(program);
    program->dirty = qtrue;

    Q_strncpyz(io_program->name, in_name, sizeof(io_program->name));
    io_program->program = index;
    io_program->attribs = in_attribs;

    return qtrue;
}



/* Releases renderergl2's hold; the program itself stays for the next map (see vk_program.h). */
void vk_program_free(shaderProgram_t* io_program) {
    if (io_program->program > 0 && io_program->program < VK_MAX_PROGRAMS) {
        vk_programs[io_program->program].bound = qfalse;
    }

    io_program->program = 0;
}



/* The device must be idle and every pipeline destroyed. */
void vk_shader_shutdown(void) {
    int i;

    for (i = 1; i < VK_MAX_PROGRAMS; i++) {
        vkProgram_t* program = &vk_programs[i];

        if (!program->inUse) {
            continue;
        }
        vkDestroyPipelineLayout(vk.device, program->layout, NULL);
        vkDestroyDescriptorSetLayout(vk.device, program->setLayout, NULL);
        vkDestroyShaderModule(vk.device, program->vs, NULL);
        vkDestroyShaderModule(vk.device, program->fs, NULL);
        if (program->block) {
            ri.Free(program->block);
        }
        Com_Memset(program, 0, sizeof(*program));
    }
}



/*
 * GL's glGetUniformLocation: whether the program uses a uniform, found by its
 * GL name in the uniform block or among the samplers.
 */
qboolean vk_program_bind_uniform(shaderProgram_t* io_program, int in_uniformNum, const char* in_name) {
    vkProgram_t* program = &vk_programs[io_program->program];
    uint32_t     i;

    for (i = 0; i < program->numMembers; i++) {
        if (!strcmp(program->members[i].name, in_name)) {
            program->uniformMember[in_uniformNum] = i;
            return qtrue;
        }
    }

    for (i = 0; i < program->numSamplers; i++) {
        if (!strcmp(program->samplers[i].name, in_name)) {
            program->uniformSampler[in_uniformNum] = i;
            return qtrue;
        }
    }

    return qfalse;
}



/*
 * Writes count elements of in_elemBytes each into the block, at the member's
 * std140 offset and array stride. For a sampler, the int value is the texture
 * unit it reads from.
 */
void vk_program_set_uniform(shaderProgram_t* io_program, int in_uniformNum, const void* in_data, int in_elemBytes, int in_count) {
    vkProgram_t*         program = &vk_programs[io_program->program];
    const vkProgramMember_t* member;
    int                  index = program->uniformMember[in_uniformNum];
    int                  stride;
    int                  i;

    if (index < 0) {
        if (program->uniformSampler[in_uniformNum] >= 0) {
            program->samplers[program->uniformSampler[in_uniformNum]].tmu = *(const int*)in_data;
            program->samplersDirty = qtrue;
        }
        return;
    }

    member = &program->members[index];
    stride = member->stride ? (int)member->stride : in_elemBytes;  // SPIR-V's layout, in the GL caller's int

    if (stride * (in_count - 1) + in_elemBytes > (int)member->size) {
        ri.Error(ERR_DROP, "Vulkan: program %s: uniform %s written past its size", program->name, member->name);
    }

    for (i = 0; i < in_count; i++) {
        Com_Memcpy(program->block + member->offset + i * stride, (const byte*)in_data + i * in_elemBytes, in_elemBytes);
    }

    program->dirty = qtrue;
}



/* Checks that the enum values baked into the SPIR-V are the ones this build uses. */
void vk_shader_check_constants(void) {
    static const struct {
        const char* name;
        int         value;
    } expected[] = {
        {"DGEN_WAVE_SIN", DGEN_WAVE_SIN},
        {"DGEN_WAVE_SQUARE", DGEN_WAVE_SQUARE},
        {"DGEN_WAVE_TRIANGLE", DGEN_WAVE_TRIANGLE},
        {"DGEN_WAVE_SAWTOOTH", DGEN_WAVE_SAWTOOTH},
        {"DGEN_WAVE_INVERSE_SAWTOOTH", DGEN_WAVE_INVERSE_SAWTOOTH},
        {"DGEN_BULGE", DGEN_BULGE},
        {"DGEN_MOVE", DGEN_MOVE},
        {"TCGEN_LIGHTMAP", TCGEN_LIGHTMAP},
        {"TCGEN_TEXTURE", TCGEN_TEXTURE},
        {"TCGEN_ENVIRONMENT_MAPPED", TCGEN_ENVIRONMENT_MAPPED},
        {"TCGEN_FOG", TCGEN_FOG},
        {"TCGEN_VECTOR", TCGEN_VECTOR},
        {"CGEN_LIGHTING_DIFFUSE", CGEN_LIGHTING_DIFFUSE},
        {"AGEN_LIGHTING_SPECULAR", AGEN_LIGHTING_SPECULAR},
        {"AGEN_PORTAL", AGEN_PORTAL},
    };
    int i, j;

    for (i = 0; i < VK_ARRAY_LEN(expected); i++) {
        for (j = 0; j < vk_numShaderConstants; j++) {
            if (!strcmp(vk_shaderConstants[j].name, expected[i].name)) {
                break;
            }
        }
        if (j == vk_numShaderConstants || vk_shaderConstants[j].value != expected[i].value) {
            ri.Error(ERR_FATAL, "Vulkan: shaders were built with a different %s; rebuild them", expected[i].name);
        }
    }
}
