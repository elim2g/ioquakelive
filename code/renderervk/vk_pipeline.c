/*
 * vk_pipeline.c -- graphics pipelines, created on first use and cached by
 * the state the pipeline fixes: program, vertex formats and strides (dynamic
 * stride needs Metal 3.1 under MoltenVK), blend, colour mask, polygon mode
 * and render target formats. Viewport, scissor, cull, depth test/write/compare
 * and depth bias are dynamic state set by vk_state.c.
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_program.h"

#define VK_PIPELINE_HASH_SIZE 4096  // power of two

typedef struct {
    qboolean        used;
    vkPipelineKey_t key;
    VkPipeline      pipeline;
} vkPipelineEntry_t;

static vkPipelineEntry_t s_pipelines[VK_PIPELINE_HASH_SIZE];
static int               s_numPipelines;
static VkPipelineCache   s_cache;
static cvar_t*           r_vkLogPipelineHitches;

#define VK_PIPELINE_CACHE_FILE "vkpipelinecache.dat"  // .dat: a pure server still lets the home path supply it



/* The cache file's header (VkPipelineCacheHeaderVersionOne) names this device and driver build. */
static qboolean vk_pipeline_cache_matches(const void* in_data, uint32_t in_size) {
    const byte* data = in_data;
    uint32_t    headerSize, version, vendorID, deviceID;

    if (in_size < 16 + VK_UUID_SIZE) {
        return qfalse;
    }

    Com_Memcpy(&headerSize, data, 4);
    Com_Memcpy(&version, data + 4, 4);
    Com_Memcpy(&vendorID, data + 8, 4);
    Com_Memcpy(&deviceID, data + 12, 4);

    return headerSize >= 16 + VK_UUID_SIZE && headerSize <= in_size && version == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && vendorID == vk.deviceProperties.vendorID && deviceID == vk.deviceProperties.deviceID && !memcmp(data + 16, vk.deviceProperties.pipelineCacheUUID, VK_UUID_SIZE);
}



void vk_pipeline_init(void) {
    VkPipelineCacheCreateInfo info = {0};
    void*                     data = NULL;
    long                      size;

    r_vkLogPipelineHitches = ri.Cvar_Get("r_vkLogPipelineHitches", "0", CVAR_ARCHIVE);
    ri.Cvar_SetDescription(r_vkLogPipelineHitches, "Print each Vulkan pipeline created while a level is being played. For development.");

    Com_Memset(s_pipelines, 0, sizeof(s_pipelines));
    s_numPipelines = 0;

    // only a cache this device wrote is offered to the driver (which checks it again)
    size = ri.FS_ReadFile(VK_PIPELINE_CACHE_FILE, &data);
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    if (data && size > 0 && vk_pipeline_cache_matches(data, (uint32_t)size)) {
        info.initialDataSize = size;
        info.pInitialData    = data;
    }
    if (vkCreatePipelineCache(vk.device, &info, NULL, &s_cache) != VK_SUCCESS) {
        info.initialDataSize = 0;
        info.pInitialData    = NULL;
        VK_CHECK(vkCreatePipelineCache(vk.device, &info, NULL, &s_cache));
    }
    if (data) {
        ri.FS_FreeFile(data);
    }
}



/* The device must be idle. */
void vk_pipeline_shutdown(void) {
    size_t size = 0;
    int    i;

    if (s_cache && vkGetPipelineCacheData(vk.device, s_cache, &size, NULL) == VK_SUCCESS && size > 0) {
        void* data = ri.Malloc((int)size);

        if (vkGetPipelineCacheData(vk.device, s_cache, &size, data) == VK_SUCCESS) {
            ri.FS_WriteFile(VK_PIPELINE_CACHE_FILE, data, (int)size);
        }
        ri.Free(data);
    }

    for (i = 0; i < VK_PIPELINE_HASH_SIZE; i++) {
        if (s_pipelines[i].used) {
            vkDestroyPipeline(vk.device, s_pipelines[i].pipeline, NULL);
        }
    }

    if (s_cache) {
        vkDestroyPipelineCache(vk.device, s_cache, NULL);
        s_cache = VK_NULL_HANDLE;
    }

    Com_Memset(s_pipelines, 0, sizeof(s_pipelines));
    s_numPipelines = 0;
}



static uint32_t vk_pipeline_hash(const vkPipelineKey_t* in_key) {
    const byte* p = (const byte*)in_key;
    uint32_t    hash = 2166136261u;
    size_t      i;

    for (i = 0; i < sizeof(*in_key); i++) {
        hash = (hash ^ p[i]) * 16777619u;
    }

    return hash;
}



static VkBlendFactor vk_blend_factor(int in_glFactor) {
    switch (in_glFactor) {
        case GL_ZERO:                return VK_BLEND_FACTOR_ZERO;
        case GL_ONE:                 return VK_BLEND_FACTOR_ONE;
        case GL_SRC_COLOR:           return VK_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_DST_COLOR:           return VK_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case GL_SRC_ALPHA:           return VK_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA:           return VK_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_SRC_ALPHA_SATURATE:  return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default:                     return VK_BLEND_FACTOR_ONE;
    }
}



static VkPipeline vk_pipeline_create(const vkPipelineKey_t* in_key) {
    const vkProgram_t*                     program = &vk_programs[in_key->program];
    VkPipelineShaderStageCreateInfo        stages[2];
    VkVertexInputBindingDescription        bindings[ATTR_INDEX_COUNT];
    VkVertexInputAttributeDescription      attributes[ATTR_INDEX_COUNT];
    VkPipelineVertexInputStateCreateInfo   vertexInput = {0};
    VkPipelineInputAssemblyStateCreateInfo inputAssembly = {0};
    VkPipelineViewportStateCreateInfo      viewport = {0};
    VkPipelineRasterizationStateCreateInfo raster = {0};
    VkPipelineMultisampleStateCreateInfo   multisample = {0};
    VkPipelineDepthStencilStateCreateInfo  depthStencil = {0};
    VkPipelineColorBlendAttachmentState    blendAttachments[VK_MAX_COLOR_ATTACHMENTS];
    VkPipelineColorBlendStateCreateInfo    blend = {0};
    VkPipelineDynamicStateCreateInfo       dynamic = {0};
    VkPipelineRenderingCreateInfo          rendering = {0};
    VkGraphicsPipelineCreateInfo           info = {0};
    VkFormat                               colorFormats[VK_MAX_COLOR_ATTACHMENTS];
    VkPipeline                             pipeline;
    uint32_t                               numInputs = 0;
    int                                    attr;
    uint32_t                               i;
    // vk_state_set_fullscreen sets each of these too: keep them in step
    static const VkDynamicState            dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_LINE_WIDTH,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };

    Com_Memset(stages, 0, sizeof(stages));
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = program->vs;
    stages[0].pName  = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = program->fs;
    stages[1].pName  = "main";

    // one binding per vertex input location
    for (attr = 0; attr < ATTR_INDEX_COUNT; attr++) {
        if (!(program->attribMask & (1u << attr))) {
            continue;
        }
        bindings[numInputs].binding   = attr;
        bindings[numInputs].stride    = in_key->vertexStrides[attr];
        bindings[numInputs].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        attributes[numInputs].location = attr;
        attributes[numInputs].binding  = attr;
        attributes[numInputs].format   = in_key->vertexFormats[attr];
        attributes[numInputs].offset   = 0;
        numInputs++;
    }

    vertexInput.sType                           = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount   = numInputs;
    vertexInput.pVertexBindingDescriptions      = bindings;
    vertexInput.vertexAttributeDescriptionCount = numInputs;
    vertexInput.pVertexAttributeDescriptions    = attributes;

    inputAssembly.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    viewport.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = 1;
    viewport.scissorCount  = 1;

    raster.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = (in_key->polygonLine && vk.fillModeNonSolid) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.lineWidth   = 1.0f;

    multisample.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    Com_Memset(blendAttachments, 0, sizeof(blendAttachments));
    for (i = 0; i < in_key->numColorFormats; i++) {
        VkPipelineColorBlendAttachmentState* attachment = &blendAttachments[i];

        if (in_key->blendEnable) {
            attachment->blendEnable         = VK_TRUE;
            attachment->srcColorBlendFactor = vk_blend_factor(in_key->blendSrc);
            attachment->dstColorBlendFactor = vk_blend_factor(in_key->blendDst);
            attachment->colorBlendOp        = VK_BLEND_OP_ADD;
            attachment->srcAlphaBlendFactor = attachment->srcColorBlendFactor;
            attachment->dstAlphaBlendFactor = attachment->dstColorBlendFactor;
            attachment->alphaBlendOp        = VK_BLEND_OP_ADD;
        }
        attachment->colorWriteMask = in_key->colorMask;
        colorFormats[i]            = in_key->colorFormats[i];
    }

    blend.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = in_key->numColorFormats;
    blend.pAttachments    = blendAttachments;

    dynamic.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = ARRAY_LEN(dynamicStates);
    dynamic.pDynamicStates    = dynamicStates;

    rendering.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount    = in_key->numColorFormats;
    rendering.pColorAttachmentFormats = colorFormats;
    rendering.depthAttachmentFormat   = in_key->depthFormat;
    rendering.stencilAttachmentFormat = in_key->stencilFormat;

    info.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext               = &rendering;
    info.stageCount          = 2;
    info.pStages             = stages;
    info.pVertexInputState   = &vertexInput;
    info.pInputAssemblyState = &inputAssembly;
    info.pViewportState      = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState   = &multisample;
    info.pDepthStencilState  = &depthStencil;
    info.pColorBlendState    = &blend;
    info.pDynamicState       = &dynamic;
    info.layout              = program->layout;

    VK_CHECK(vkCreateGraphicsPipelines(vk.device, s_cache, 1, &info, NULL, &pipeline));

    if (r_vkLogPipelineHitches->integer && tr.worldMapLoaded) {
        ri.Printf(PRINT_ALL, "Vulkan: created pipeline for %s during play\n", program->name);
    }

    return pipeline;
}



/* The pipeline for a key, created on first use. */
VkPipeline vk_pipeline_get(const vkPipelineKey_t* in_key) {
    uint32_t           hash = vk_pipeline_hash(in_key);
    int                i;
    vkPipelineEntry_t* entry;

    for (i = 0; i < VK_PIPELINE_HASH_SIZE; i++) {
        entry = &s_pipelines[(hash + i) & (VK_PIPELINE_HASH_SIZE - 1)];
        if (!entry->used) {
            break;
        }
        if (!memcmp(&entry->key, in_key, sizeof(*in_key))) {
            return entry->pipeline;
        }
    }

    if (i == VK_PIPELINE_HASH_SIZE || s_numPipelines >= VK_PIPELINE_HASH_SIZE * 3 / 4) {
        ri.Error(ERR_DROP, "Vulkan: pipeline cache full");
    }

    entry->used     = qtrue;
    entry->key      = *in_key;
    entry->pipeline = vk_pipeline_create(in_key);
    s_numPipelines++;

    return entry->pipeline;
}



int vk_pipeline_count(void) {
    return s_numPipelines;
}
