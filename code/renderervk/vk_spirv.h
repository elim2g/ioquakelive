/*
 * vk_spirv.h -- minimal SPIR-V reflection: one shader module's uniform block
 * layout, sampler bindings and stage interface, looked up by name.
 *
 * Depends only on the C standard library. Booleans are plain ints.
 */

#ifndef VK_SPIRV_H
#define VK_SPIRV_H

#include <stddef.h>
#include <stdint.h>

#define VK_SPIRV_MAX_NAME      64
#define VK_SPIRV_MAX_MEMBERS   96
#define VK_SPIRV_MAX_SAMPLERS  16
#define VK_SPIRV_MAX_IO        32

// SPIR-V ExecutionModel values
#define VK_SPIRV_STAGE_VERTEX    0
#define VK_SPIRV_STAGE_FRAGMENT  4
#define VK_SPIRV_STAGE_COMPUTE   5

// SPIR-V Dim values
#define VK_SPIRV_DIM_1D       0
#define VK_SPIRV_DIM_2D       1
#define VK_SPIRV_DIM_3D       2
#define VK_SPIRV_DIM_CUBE     3
#define VK_SPIRV_DIM_RECT     4
#define VK_SPIRV_DIM_BUFFER   5
#define VK_SPIRV_DIM_SUBPASS  6

typedef enum {
    VK_SPIRV_TYPE_OTHER,
    VK_SPIRV_TYPE_FLOAT,
    VK_SPIRV_TYPE_INT,
    VK_SPIRV_TYPE_UINT,
    VK_SPIRV_TYPE_BOOL,
    VK_SPIRV_TYPE_STRUCT
} vkSpirvBaseType_t;

typedef enum {
    VK_SPIRV_SAMPLER_COMBINED,  // sampler2D etc.
    VK_SPIRV_SAMPLER_IMAGE,     // texture2D / image2D
    VK_SPIRV_SAMPLER_SAMPLER    // sampler / samplerShadow
} vkSpirvSamplerKind_t;

/*
 * The coarse type of a block member or interface variable: a scalar
 * (vecSize 1, columns 1), a vector (vecSize N, columns 1) or a matrix with
 * `columns` columns of `vecSize` components. Arrays of arrays are flattened.
 */
typedef struct {
    vkSpirvBaseType_t baseType;
    uint32_t          vecSize;
    uint32_t          columns;
    uint32_t          arrayLength;  // 0 when not an array
} vkSpirvType_t;

typedef struct {
    char          name[VK_SPIRV_MAX_NAME];
    vkSpirvType_t type;
    uint32_t      offset;
    uint32_t      size;          // bytes covered, from the decorations: stride * length for arrays
    uint32_t      arrayStride;   // innermost stride; 0 when not an array
    uint32_t      matrixStride;  // 0 when not a matrix
    int           rowMajor;
} vkSpirvMember_t;

typedef struct {
    char                 name[VK_SPIRV_MAX_NAME];
    vkSpirvSamplerKind_t kind;
    uint32_t             set;
    uint32_t             binding;
    uint32_t             dim;           // VK_SPIRV_DIM_*; 0 for a plain sampler
    int                  depth;         // shadow sampler / depth image
    int                  arrayed;       // sampler2DArray etc.
    int                  multisampled;
    vkSpirvBaseType_t    sampledType;   // FLOAT, INT or UINT; OTHER for a plain sampler
    uint32_t             arraySize;     // descriptor count when an array of samplers, else 0
} vkSpirvSampler_t;

typedef struct {
    char          name[VK_SPIRV_MAX_NAME];
    uint32_t      location;
    vkSpirvType_t type;
} vkSpirvVariable_t;

/*
 * About 17 KB; keep it off small stacks. The block size is the end of its
 * last-ending member (offset + size), which is what a descriptor range must
 * cover; it is not rounded up to 16. After a failed reflection the contents
 * are partial and must not be used.
 */
typedef struct {
    uint32_t          stage;  // VK_SPIRV_STAGE_* (the raw ExecutionModel)
    char              entryPoint[VK_SPIRV_MAX_NAME];

    int               hasBlock;
    char              blockName[VK_SPIRV_MAX_NAME];
    uint32_t          blockSet;
    uint32_t          blockBinding;
    uint32_t          blockSize;
    uint32_t          numMembers;
    vkSpirvMember_t   members[VK_SPIRV_MAX_MEMBERS];

    uint32_t          numSamplers;
    vkSpirvSampler_t  samplers[VK_SPIRV_MAX_SAMPLERS];

    uint32_t          numInputs;
    vkSpirvVariable_t inputs[VK_SPIRV_MAX_IO];   // built-ins skipped
    uint32_t          numOutputs;
    vkSpirvVariable_t outputs[VK_SPIRV_MAX_IO];
} vkSpirvReflection_t;

/*
 * Reflects one SPIR-V module with a single entry point. Returns 1 on success;
 * on failure returns 0 and writes a message to out_error (which may be NULL).
 * Rejects anything it cannot describe exactly: storage buffers, push
 * constants, more than one uniform block, unnamed members or resources.
 */
int vk_spirv_reflect(const uint32_t* in_words, size_t in_numWords, vkSpirvReflection_t* out_reflection, char* out_error, size_t in_errorSize);

const vkSpirvMember_t*   vk_spirv_find_member(const vkSpirvReflection_t* in_reflection, const char* in_name);
const vkSpirvSampler_t*  vk_spirv_find_sampler(const vkSpirvReflection_t* in_reflection, const char* in_name);
const vkSpirvVariable_t* vk_spirv_find_input(const vkSpirvReflection_t* in_reflection, const char* in_name);
const vkSpirvVariable_t* vk_spirv_find_output(const vkSpirvReflection_t* in_reflection, const char* in_name);

#endif
