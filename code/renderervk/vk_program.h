/*
 * vk_program.h -- programs and pipelines, shared by vk_shader.c,
 * vk_pipeline.c and vk_state.c.
 */

#ifndef VK_PROGRAM_H
#define VK_PROGRAM_H

#define VK_MAX_PROGRAMS          512
#define VK_PROGRAM_MAX_MEMBERS   96
#define VK_PROGRAM_MAX_SAMPLERS  16
#define VK_MAX_COLOR_ATTACHMENTS 4

typedef struct {
    char     name[64];
    uint32_t offset;
    uint32_t size;
    uint32_t stride;  // array stride; 0 when not an array
} vkProgramMember_t;

typedef struct {
    char               name[64];
    uint32_t           binding;
    VkShaderStageFlags stages;
    qboolean           cube;
    qboolean           shadow;
    int                tmu;  // the texture unit it reads, set through GLSL_SetUniformInt
} vkProgramSampler_t;


/*
 * Programs live as long as the device: a map change frees renderergl2's
 * shaderProgram_t and creates it again, and reusing the program for the same
 * SPIR-V keeps every pipeline built from it.
 */
typedef struct {
    qboolean              inUse;
    qboolean              bound;   // a shaderProgram_t refers to it now
    const void*           binary;  // its vkShaderBinary_t
    char                  name[MAX_QPATH];
    VkShaderModule        vs, fs;
    VkDescriptorSetLayout setLayout;
    VkPipelineLayout      layout;
    uint32_t              attribMask;  // vertex input locations (ATTR_INDEX_*) the vertex stage reads

    // uniform block: a CPU copy written by GLSL_SetUniform*, uploaded when dirty
    uint32_t              blockBinding;
    uint32_t              blockSize;   // 0 when the program has no loose uniforms
    VkShaderStageFlags    blockStages;
    byte*                 block;
    uint32_t              numMembers;
    vkProgramMember_t     members[VK_PROGRAM_MAX_MEMBERS];
    qboolean              dirty;
    VkBuffer              uploadedBuffer;  // where the block was last uploaded this frame
    VkDeviceSize          uploadedOffset;
    uint64_t              uploadedFrame;

    uint32_t              numSamplers;
    vkProgramSampler_t    samplers[VK_PROGRAM_MAX_SAMPLERS];
    qboolean              samplersDirty;

    int                   uniformMember[UNIFORM_COUNT];   // index into members, or -1
    int                   uniformSampler[UNIFORM_COUNT];  // index into samplers, or -1
} vkProgram_t;

extern vkProgram_t vk_programs[VK_MAX_PROGRAMS];

typedef struct {
    int      program;
    uint32_t vertexFormats[ATTR_INDEX_COUNT];  // VkFormat per vertex input location; 0 when unused
    uint32_t vertexStrides[ATTR_INDEX_COUNT];
    qboolean blendEnable;
    int      blendSrc, blendDst;               // GL blend factor enums
    uint32_t colorMask;                        // 4 bits, RGBA
    qboolean polygonLine;
    uint32_t numColorFormats;
    uint32_t colorFormats[VK_MAX_COLOR_ATTACHMENTS];
    uint32_t depthFormat;
    uint32_t stencilFormat;
} vkPipelineKey_t;

void       vk_pipeline_init(void);
void       vk_pipeline_shutdown(void);
VkPipeline vk_pipeline_get(const vkPipelineKey_t* in_key);
void       vk_shader_check_constants(void);
void       vk_shader_shutdown(void);

#endif  // VK_PROGRAM_H
