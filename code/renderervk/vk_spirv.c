/*
 * vk_spirv.c -- SPIR-V reflection for the GLSL-by-name uniform model: reads
 * the uniform block layout, sampler bindings and stage interface of a module.
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "vk_spirv.h"

#define SPV_MAGIC      0x07230203u
#define SPV_MAX_IDS    8192   // largest id bound accepted; rend2 modules stay under 1000
#define SPV_MAX_VARS   256    // global variables per module
#define SPV_MAX_DEPTH  16     // type nesting

// Opcodes
#define SpvOpName               5
#define SpvOpMemberName         6
#define SpvOpEntryPoint         15
#define SpvOpTypeVoid           19
#define SpvOpTypeBool           20
#define SpvOpTypeInt            21
#define SpvOpTypeFloat          22
#define SpvOpTypeVector         23
#define SpvOpTypeMatrix         24
#define SpvOpTypeImage          25
#define SpvOpTypeSampler        26
#define SpvOpTypeSampledImage   27
#define SpvOpTypeArray          28
#define SpvOpTypeRuntimeArray   29
#define SpvOpTypeStruct         30
#define SpvOpTypePointer        32
#define SpvOpTypePipe           38
#define SpvOpConstantTrue       41
#define SpvOpConstant           43
#define SpvOpConstantNull       46
#define SpvOpSpecConstantTrue   48
#define SpvOpSpecConstantOp     52
#define SpvOpFunction           54
#define SpvOpVariable           59
#define SpvOpDecorate           71
#define SpvOpMemberDecorate     72

// Decorations
#define SpvDecorationBlock          2
#define SpvDecorationBufferBlock    3
#define SpvDecorationRowMajor       4
#define SpvDecorationArrayStride    6
#define SpvDecorationMatrixStride   7
#define SpvDecorationBuiltIn        11
#define SpvDecorationLocation       30
#define SpvDecorationBinding        33
#define SpvDecorationDescriptorSet  34
#define SpvDecorationOffset         35

// Storage classes
#define SpvStorageUniformConstant  0
#define SpvStorageInput            1
#define SpvStorageUniform          2
#define SpvStorageOutput           3
#define SpvStoragePushConstant     9
#define SpvStorageStorageBuffer    12

typedef struct {
    const uint32_t* words;
    uint32_t        numWords;
    uint32_t        bound;
    uint32_t        annoEnd;   // names and decorations all precede this word
    char*           error;
    size_t          errorSize;
    uint32_t        numVars;
    uint32_t        vars[SPV_MAX_VARS];  // global variable ids
    uint32_t        defs[SPV_MAX_IDS];   // word index of each type/constant/variable definition, 0 if none
} spvContext_t;



#define SPV_OPCODE(insn)  ((insn)[0] & 0xffffu)
#define SPV_WORDS(insn)   ((insn)[0] >> 16)

#if defined(__GNUC__)
static int spv_fail(spvContext_t* io_ctx, const char* in_fmt, ...) __attribute__((format(printf, 2, 3)));
#endif

static int spv_fail(spvContext_t* io_ctx, const char* in_fmt, ...) {
    va_list args;

    if (io_ctx->error && io_ctx->errorSize) {
        va_start(args, in_fmt);
        vsnprintf(io_ctx->error, io_ctx->errorSize, in_fmt, args);
        va_end(args);
    }

    return 0;
}



/* The instruction defining in_id, if it has the opcode and at least in_minWords words. */
static const uint32_t* spv_def(const spvContext_t* in_ctx, uint32_t in_id, uint32_t in_opcode, uint32_t in_minWords) {
    const uint32_t* insn;

    if (in_id == 0 || in_id >= in_ctx->bound || in_ctx->defs[in_id] == 0)
        return NULL;

    insn = in_ctx->words + in_ctx->defs[in_id];
    if (SPV_OPCODE(insn) != in_opcode || SPV_WORDS(insn) < in_minWords)
        return NULL;

    return insn;
}



static uint32_t spv_def_opcode(const spvContext_t* in_ctx, uint32_t in_id) {
    if (in_id == 0 || in_id >= in_ctx->bound || in_ctx->defs[in_id] == 0)
        return 0;

    return SPV_OPCODE(in_ctx->words + in_ctx->defs[in_id]);
}



/* Copies the literal string starting at word in_first of insn; fails if unterminated or too long. */
static int spv_read_string(spvContext_t* io_ctx, const uint32_t* in_insn, uint32_t in_first, char* out_str, size_t in_size) {
    uint32_t numBytes = 0;
    uint32_t i;

    if (SPV_WORDS(in_insn) > in_first)
        numBytes = (SPV_WORDS(in_insn) - in_first) * 4;

    for (i = 0; i < numBytes; i++) {
        char c = (char)((in_insn[in_first + i / 4] >> (8 * (i % 4))) & 0xffu);

        if (i >= in_size)
            return spv_fail(io_ctx, "name longer than %u characters", (unsigned)(in_size - 1));
        out_str[i] = c;
        if (c == '\0')
            return 1;
    }

    return spv_fail(io_ctx, "unterminated string");
}



/* Finds an OpName for in_id; out_name is empty when there is none. */
static int spv_name(spvContext_t* io_ctx, uint32_t in_id, char* out_name, size_t in_size) {
    uint32_t off;

    out_name[0] = '\0';
    for (off = 5; off < io_ctx->annoEnd; off += SPV_WORDS(io_ctx->words + off)) {
        const uint32_t* insn = io_ctx->words + off;

        if (SPV_OPCODE(insn) == SpvOpName && SPV_WORDS(insn) >= 3 && insn[1] == in_id)
            return spv_read_string(io_ctx, insn, 2, out_name, in_size);
    }

    return 1;
}



/* 1 if in_id carries the decoration; its first operand (or 0) goes to out_value. */
static int spv_decoration(const spvContext_t* in_ctx, uint32_t in_id, uint32_t in_decoration, uint32_t* out_value) {
    uint32_t off;

    for (off = 5; off < in_ctx->annoEnd; off += SPV_WORDS(in_ctx->words + off)) {
        const uint32_t* insn = in_ctx->words + off;

        if (SPV_OPCODE(insn) == SpvOpDecorate && SPV_WORDS(insn) >= 3 && insn[1] == in_id && insn[2] == in_decoration) {
            if (out_value)
                *out_value = SPV_WORDS(insn) >= 4 ? insn[3] : 0;
            return 1;
        }
    }

    return 0;
}



static int spv_member_decoration(const spvContext_t* in_ctx, uint32_t in_struct, uint32_t in_member, uint32_t in_decoration, uint32_t* out_value) {
    uint32_t off;

    for (off = 5; off < in_ctx->annoEnd; off += SPV_WORDS(in_ctx->words + off)) {
        const uint32_t* insn = in_ctx->words + off;

        if (SPV_OPCODE(insn) == SpvOpMemberDecorate && SPV_WORDS(insn) >= 4 && insn[1] == in_struct && insn[2] == in_member && insn[3] == in_decoration) {
            if (out_value)
                *out_value = SPV_WORDS(insn) >= 5 ? insn[4] : 0;
            return 1;
        }
    }

    return 0;
}



/* The value of an integer OpConstant used as an array length. */
static int spv_array_length(spvContext_t* io_ctx, uint32_t in_id, uint32_t* out_length) {
    const uint32_t* constant = spv_def(io_ctx, in_id, SpvOpConstant, 4);
    const uint32_t* type;

    if (!constant)
        return spv_fail(io_ctx, "array length %u is not a plain constant", in_id);

    type = spv_def(io_ctx, constant[1], SpvOpTypeInt, 4);
    if (!type || (type[2] != 32 && type[2] != 64) || SPV_WORDS(constant) < 3 + type[2] / 32)
        return spv_fail(io_ctx, "array length %u is not an integer", in_id);
    if (type[2] == 64 && constant[4] != 0)
        return spv_fail(io_ctx, "array length %u is too large", in_id);
    if (constant[3] == 0)
        return spv_fail(io_ctx, "array length %u is zero", in_id);

    *out_length = constant[3];

    return 1;
}



/* Scalar base type and byte size of a bool, int or float type id. */
static int spv_scalar(spvContext_t* io_ctx, uint32_t in_id, vkSpirvBaseType_t* out_base, uint32_t* out_bytes) {
    const uint32_t* insn;

    if ((insn = spv_def(io_ctx, in_id, SpvOpTypeBool, 2)) != NULL) {
        *out_base  = VK_SPIRV_TYPE_BOOL;
        *out_bytes = 4;
        return 1;
    }

    if ((insn = spv_def(io_ctx, in_id, SpvOpTypeInt, 4)) != NULL)
        *out_base = insn[3] ? VK_SPIRV_TYPE_INT : VK_SPIRV_TYPE_UINT;
    else if ((insn = spv_def(io_ctx, in_id, SpvOpTypeFloat, 3)) != NULL)
        *out_base = VK_SPIRV_TYPE_FLOAT;
    else
        return spv_fail(io_ctx, "type %u is not a scalar", in_id);

    // only 32-bit scalars: the base type can't describe a double or a 16-bit int
    if (insn[2] != 32)
        return spv_fail(io_ctx, "type %u has an unsupported width %u", in_id, insn[2]);
    *out_bytes = insn[2] / 8;

    return 1;
}



/*
 * Coarse type of in_id with arrays stripped and flattened. out_elem receives
 * the innermost non-array type, out_stride the innermost ArrayStride (0 if
 * undecorated), out_runtime whether any level is a runtime array.
 */
static int spv_describe(spvContext_t* io_ctx, uint32_t in_id, vkSpirvType_t* out_type, uint32_t* out_elem, uint32_t* out_stride, int* out_runtime) {
    const uint32_t* insn;
    uint32_t        bytes;
    uint32_t        depth;
    uint64_t        length = 0;

    memset(out_type, 0, sizeof(*out_type));
    *out_stride  = 0;
    *out_runtime = 0;

    for (depth = 0; ; depth++) {
        uint32_t opcode = spv_def_opcode(io_ctx, in_id);
        uint32_t elemLength;

        if (depth > SPV_MAX_DEPTH)
            return spv_fail(io_ctx, "type %u nests too deeply", in_id);
        if (opcode != SpvOpTypeArray && opcode != SpvOpTypeRuntimeArray)
            break;

        insn = io_ctx->words + io_ctx->defs[in_id];
        if (SPV_WORDS(insn) < (opcode == SpvOpTypeArray ? 4u : 3u))
            return spv_fail(io_ctx, "array type %u is truncated", in_id);

        *out_stride = 0;
        spv_decoration(io_ctx, in_id, SpvDecorationArrayStride, out_stride);

        if (opcode == SpvOpTypeRuntimeArray) {
            *out_runtime = 1;
        } else {
            if (!spv_array_length(io_ctx, insn[3], &elemLength))
                return 0;
            length = length ? length * elemLength : elemLength;
            if (length > 0xffffffu)
                return spv_fail(io_ctx, "array type %u is too large", in_id);
        }

        in_id = insn[2];
    }

    out_type->arrayLength = (uint32_t)length;
    *out_elem = in_id;

    if ((insn = spv_def(io_ctx, in_id, SpvOpTypeMatrix, 4)) != NULL) {
        out_type->columns = insn[3];
        in_id = insn[2];
        if (!spv_def(io_ctx, in_id, SpvOpTypeVector, 4))
            return spv_fail(io_ctx, "matrix column type %u is not a vector", in_id);
    } else {
        out_type->columns = 1;
    }

    if ((insn = spv_def(io_ctx, in_id, SpvOpTypeVector, 4)) != NULL) {
        out_type->vecSize = insn[3];
        in_id = insn[2];
    } else {
        out_type->vecSize = 1;
    }

    switch (spv_def_opcode(io_ctx, in_id)) {
    case SpvOpTypeBool:
    case SpvOpTypeInt:
    case SpvOpTypeFloat:
        return spv_scalar(io_ctx, in_id, &out_type->baseType, &bytes);
    case SpvOpTypeStruct:
        out_type->baseType = VK_SPIRV_TYPE_STRUCT;
        return 1;
    default:
        if (out_type->columns != 1 || out_type->vecSize != 1)
            return spv_fail(io_ctx, "vector type %u has a non-scalar component", in_id);
        out_type->baseType = VK_SPIRV_TYPE_OTHER;
        return 1;
    }
}



/* Bytes a value of type in_id covers in a block, from its Offset/ArrayStride/MatrixStride decorations. */
static int spv_block_size(spvContext_t* io_ctx, uint32_t in_id, uint32_t in_matrixStride, int in_rowMajor, uint32_t in_depth, uint64_t* out_size) {
    const uint32_t*   insn;
    vkSpirvBaseType_t base;
    uint32_t          bytes;
    uint32_t          i;

    if (in_depth > SPV_MAX_DEPTH)
        return spv_fail(io_ctx, "type %u nests too deeply", in_id);

    switch (spv_def_opcode(io_ctx, in_id)) {
    case SpvOpTypeBool:
    case SpvOpTypeInt:
    case SpvOpTypeFloat:
        if (!spv_scalar(io_ctx, in_id, &base, &bytes))
            return 0;
        *out_size = bytes;
        return 1;

    case SpvOpTypeVector:
        if (!(insn = spv_def(io_ctx, in_id, SpvOpTypeVector, 4)) || !spv_scalar(io_ctx, insn[2], &base, &bytes))
            return spv_fail(io_ctx, "bad vector type %u", in_id);
        *out_size = (uint64_t)bytes * insn[3];
        return 1;

    case SpvOpTypeMatrix: {
        const uint32_t* column;

        if (!(insn = spv_def(io_ctx, in_id, SpvOpTypeMatrix, 4)) || !(column = spv_def(io_ctx, insn[2], SpvOpTypeVector, 4)))
            return spv_fail(io_ctx, "bad matrix type %u", in_id);
        if (in_matrixStride == 0)
            return spv_fail(io_ctx, "matrix type %u has no MatrixStride", in_id);
        *out_size = (uint64_t)in_matrixStride * (in_rowMajor ? column[3] : insn[3]);
        return 1;
    }

    case SpvOpTypeArray: {
        uint32_t stride;
        uint32_t length;

        if (!(insn = spv_def(io_ctx, in_id, SpvOpTypeArray, 4)))
            return spv_fail(io_ctx, "bad array type %u", in_id);
        if (!spv_decoration(io_ctx, in_id, SpvDecorationArrayStride, &stride) || stride == 0)
            return spv_fail(io_ctx, "array type %u has no ArrayStride", in_id);
        if (!spv_array_length(io_ctx, insn[3], &length))
            return 0;
        *out_size = (uint64_t)stride * length;
        return 1;
    }

    case SpvOpTypeRuntimeArray:
        *out_size = 0;
        return 1;

    case SpvOpTypeStruct: {
        uint64_t end = 0;

        insn = io_ctx->words + io_ctx->defs[in_id];
        for (i = 0; i + 2 < SPV_WORDS(insn); i++) {
            uint32_t offset;
            uint32_t matrixStride = 0;
            uint64_t size;

            if (!spv_member_decoration(io_ctx, in_id, i, SpvDecorationOffset, &offset))
                return spv_fail(io_ctx, "struct %u member %u has no Offset", in_id, i);
            spv_member_decoration(io_ctx, in_id, i, SpvDecorationMatrixStride, &matrixStride);
            if (!spv_block_size(io_ctx, insn[2 + i], matrixStride, spv_member_decoration(io_ctx, in_id, i, SpvDecorationRowMajor, NULL), in_depth + 1, &size))
                return 0;
            if (offset + size > end)
                end = offset + size;
        }
        *out_size = end;
        return 1;
    }

    default:
        return spv_fail(io_ctx, "type %u cannot be laid out in a block", in_id);
    }
}



/* --- Resources --- */

static int spv_reflect_block(spvContext_t* io_ctx, const uint32_t* in_var, uint32_t in_struct, vkSpirvReflection_t* io_refl) {
    const uint32_t* type = io_ctx->words + io_ctx->defs[in_struct];
    uint32_t        numMembers = SPV_WORDS(type) - 2;
    int             hasOffset[VK_SPIRV_MAX_MEMBERS];
    uint32_t        off;
    uint32_t        i;

    if (io_refl->hasBlock)
        return spv_fail(io_ctx, "more than one uniform block");
    if (numMembers > VK_SPIRV_MAX_MEMBERS)
        return spv_fail(io_ctx, "uniform block has %u members, more than %d", numMembers, VK_SPIRV_MAX_MEMBERS);
    if (!spv_decoration(io_ctx, in_var[2], SpvDecorationDescriptorSet, &io_refl->blockSet) || !spv_decoration(io_ctx, in_var[2], SpvDecorationBinding, &io_refl->blockBinding))
        return spv_fail(io_ctx, "uniform block has no set or binding");
    if (!spv_name(io_ctx, in_struct, io_refl->blockName, sizeof(io_refl->blockName)))
        return 0;

    io_refl->hasBlock   = 1;
    io_refl->numMembers = numMembers;
    memset(hasOffset, 0, sizeof(hasOffset));

    // one pass over the annotations rather than one per member and decoration
    for (off = 5; off < io_ctx->annoEnd; off += SPV_WORDS(io_ctx->words + off)) {
        const uint32_t*  insn = io_ctx->words + off;
        vkSpirvMember_t* member;

        if (SPV_WORDS(insn) < 4 || insn[1] != in_struct || insn[2] >= numMembers)
            continue;

        member = &io_refl->members[insn[2]];
        if (SPV_OPCODE(insn) == SpvOpMemberName) {
            if (!spv_read_string(io_ctx, insn, 3, member->name, sizeof(member->name)))
                return 0;
        } else if (SPV_OPCODE(insn) == SpvOpMemberDecorate) {
            uint32_t value = SPV_WORDS(insn) >= 5 ? insn[4] : 0;

            switch (insn[3]) {
            case SpvDecorationOffset:       member->offset = value; hasOffset[insn[2]] = 1; break;
            case SpvDecorationMatrixStride: member->matrixStride = value; break;
            case SpvDecorationRowMajor:     member->rowMajor = 1; break;
            default: break;
            }
        }
    }

    for (i = 0; i < numMembers; i++) {
        vkSpirvMember_t* member = &io_refl->members[i];
        uint32_t         elem;
        int              runtime;
        uint64_t         size;
        uint64_t         end;

        if (!member->name[0])
            return spv_fail(io_ctx, "uniform block member %u has no name", i);
        if (!hasOffset[i])
            return spv_fail(io_ctx, "uniform block member %s has no Offset", member->name);
        if (!spv_describe(io_ctx, type[2 + i], &member->type, &elem, &member->arrayStride, &runtime))
            return 0;
        if (runtime)
            return spv_fail(io_ctx, "uniform block member %s is a runtime array", member->name);
        if (member->type.columns == 1)
            member->matrixStride = 0;
        if (!spv_block_size(io_ctx, type[2 + i], member->matrixStride, member->rowMajor, 0, &size))
            return 0;

        end = (uint64_t)member->offset + size;
        if (end > 0xffffffu)
            return spv_fail(io_ctx, "uniform block member %s ends past 16 MB", member->name);
        member->size = (uint32_t)size;
        if (end > io_refl->blockSize)
            io_refl->blockSize = (uint32_t)end;
    }

    return 1;
}



static int spv_reflect_sampler(spvContext_t* io_ctx, const uint32_t* in_var, uint32_t in_type, vkSpirvReflection_t* io_refl) {
    vkSpirvSampler_t* sampler;
    vkSpirvType_t     arrayed;
    const uint32_t*   insn;
    uint32_t          elem;
    uint32_t          stride;
    int               runtime;

    if (io_refl->numSamplers >= VK_SPIRV_MAX_SAMPLERS)
        return spv_fail(io_ctx, "more than %d samplers", VK_SPIRV_MAX_SAMPLERS);

    sampler = &io_refl->samplers[io_refl->numSamplers];
    memset(sampler, 0, sizeof(*sampler));
    if (!spv_name(io_ctx, in_var[2], sampler->name, sizeof(sampler->name)))
        return 0;
    if (!sampler->name[0])
        return spv_fail(io_ctx, "sampler variable %u has no name", in_var[2]);
    if (!spv_decoration(io_ctx, in_var[2], SpvDecorationDescriptorSet, &sampler->set) || !spv_decoration(io_ctx, in_var[2], SpvDecorationBinding, &sampler->binding))
        return spv_fail(io_ctx, "sampler %s has no set or binding", sampler->name);

    if (!spv_describe(io_ctx, in_type, &arrayed, &elem, &stride, &runtime))
        return 0;
    if (runtime)
        return spv_fail(io_ctx, "sampler %s is a runtime array", sampler->name);
    sampler->arraySize = arrayed.arrayLength;

    if ((insn = spv_def(io_ctx, elem, SpvOpTypeSampler, 2)) != NULL) {
        sampler->kind        = VK_SPIRV_SAMPLER_SAMPLER;
        sampler->sampledType = VK_SPIRV_TYPE_OTHER;
        io_refl->numSamplers++;
        return 1;
    }

    sampler->kind = VK_SPIRV_SAMPLER_IMAGE;
    if ((insn = spv_def(io_ctx, elem, SpvOpTypeSampledImage, 3)) != NULL) {
        sampler->kind = VK_SPIRV_SAMPLER_COMBINED;
        elem = insn[2];
    }

    if (!(insn = spv_def(io_ctx, elem, SpvOpTypeImage, 9)))
        return spv_fail(io_ctx, "uniform %s is not an image or sampler", sampler->name);

    if (insn[7] == 2)
        return spv_fail(io_ctx, "uniform %s is a storage image", sampler->name);

    sampler->dim          = insn[3];
    sampler->depth        = insn[4] == 1;
    sampler->arrayed      = insn[5] != 0;
    sampler->multisampled = insn[6] != 0;

    switch (spv_def_opcode(io_ctx, insn[2])) {
    case SpvOpTypeFloat:
        sampler->sampledType = VK_SPIRV_TYPE_FLOAT;
        break;
    case SpvOpTypeInt: {
        const uint32_t* sampled = spv_def(io_ctx, insn[2], SpvOpTypeInt, 4);

        if (!sampled)
            return spv_fail(io_ctx, "image %s has a bad sampled type", sampler->name);
        sampler->sampledType = sampled[3] ? VK_SPIRV_TYPE_INT : VK_SPIRV_TYPE_UINT;
        break;
    }
    default:
        sampler->sampledType = VK_SPIRV_TYPE_OTHER;
        break;
    }

    io_refl->numSamplers++;

    return 1;
}



static int spv_reflect_interface(spvContext_t* io_ctx, const uint32_t* in_var, uint32_t in_type, vkSpirvVariable_t* io_list, uint32_t* io_count) {
    vkSpirvVariable_t* var;
    uint32_t           elem;
    uint32_t           stride;
    int                runtime;

    // gl_Position and friends: either the variable or its gl_PerVertex block members are BuiltIn
    if (spv_decoration(io_ctx, in_var[2], SpvDecorationBuiltIn, NULL))
        return 1;

    if (*io_count >= VK_SPIRV_MAX_IO)
        return spv_fail(io_ctx, "more than %d inputs or outputs", VK_SPIRV_MAX_IO);

    var = &io_list[*io_count];
    memset(var, 0, sizeof(*var));
    if (!spv_describe(io_ctx, in_type, &var->type, &elem, &stride, &runtime))
        return 0;
    if (var->type.baseType == VK_SPIRV_TYPE_STRUCT && spv_member_decoration(io_ctx, elem, 0, SpvDecorationBuiltIn, NULL))
        return 1;

    if (!spv_name(io_ctx, in_var[2], var->name, sizeof(var->name)))
        return 0;
    if (!var->name[0])
        return spv_fail(io_ctx, "interface variable %u has no name", in_var[2]);
    if (!spv_decoration(io_ctx, in_var[2], SpvDecorationLocation, &var->location))
        return spv_fail(io_ctx, "interface variable %s has no Location", var->name);

    (*io_count)++;

    return 1;
}



/* --- Module --- */

/* Validates every instruction's length and indexes definitions, globals and the entry point. */
static int spv_index(spvContext_t* io_ctx, vkSpirvReflection_t* io_refl) {
    uint32_t numEntryPoints = 0;
    uint32_t off;

    for (off = 5; off < io_ctx->numWords; ) {
        const uint32_t* insn   = io_ctx->words + off;
        uint32_t        wc     = SPV_WORDS(insn);
        uint32_t        opcode = SPV_OPCODE(insn);
        uint32_t        id     = 0;
        int             hasId  = 0;

        if (wc == 0 || wc > io_ctx->numWords - off)
            return spv_fail(io_ctx, "instruction at word %u overruns the module", off);

        if (opcode >= SpvOpTypeVoid && opcode <= SpvOpTypePipe) {
            if (wc < 2)
                return spv_fail(io_ctx, "type at word %u is truncated", off);
            id    = insn[1];
            hasId = 1;
        } else if ((opcode >= SpvOpConstantTrue && opcode <= SpvOpConstantNull) || (opcode >= SpvOpSpecConstantTrue && opcode <= SpvOpSpecConstantOp) || opcode == SpvOpVariable) {
            if (wc < (opcode == SpvOpVariable ? 4u : 3u))
                return spv_fail(io_ctx, "definition at word %u is truncated", off);
            id    = insn[2];
            hasId = 1;
        } else if (opcode == SpvOpEntryPoint) {
            if (wc < 4)
                return spv_fail(io_ctx, "entry point at word %u is truncated", off);
            if (++numEntryPoints > 1)
                return spv_fail(io_ctx, "more than one entry point");
            io_refl->stage = insn[1];
            if (!spv_read_string(io_ctx, insn, 3, io_refl->entryPoint, sizeof(io_refl->entryPoint)))
                return 0;
        } else if (opcode == SpvOpFunction && io_ctx->annoEnd == 0) {
            io_ctx->annoEnd = off;
        }

        if (hasId) {
            if (id == 0 || id >= io_ctx->bound)
                return spv_fail(io_ctx, "id %u at word %u is out of bounds", id, off);
            if (io_ctx->defs[id])
                return spv_fail(io_ctx, "id %u is defined twice", id);
            io_ctx->defs[id] = off;

            if (opcode == SpvOpVariable && insn[3] != 7 /* Function */) {
                if (io_ctx->numVars >= SPV_MAX_VARS)
                    return spv_fail(io_ctx, "more than %d global variables", SPV_MAX_VARS);
                io_ctx->vars[io_ctx->numVars++] = id;
            }
        }

        off += wc;
    }

    if (io_ctx->annoEnd == 0)
        io_ctx->annoEnd = io_ctx->numWords;
    if (numEntryPoints == 0)
        return spv_fail(io_ctx, "no entry point");

    return 1;
}



int vk_spirv_reflect(const uint32_t* in_words, size_t in_numWords, vkSpirvReflection_t* out_reflection, char* out_error, size_t in_errorSize) {
    spvContext_t ctx;
    uint32_t     i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.error     = out_error;
    ctx.errorSize = in_errorSize;
    if (out_error && in_errorSize)
        out_error[0] = '\0';
    memset(out_reflection, 0, sizeof(*out_reflection));

    // --- Header ---
    if (!in_words || in_numWords < 5)
        return spv_fail(&ctx, "module is shorter than its header");
    if (in_numWords > 0x3fffffffu)
        return spv_fail(&ctx, "module is too large");
    if (in_words[0] != SPV_MAGIC)
        return spv_fail(&ctx, in_words[0] == 0x03022307u ? "module has the wrong byte order" : "bad SPIR-V magic number");
    if (in_words[3] == 0 || in_words[3] > SPV_MAX_IDS)
        return spv_fail(&ctx, "id bound %u is outside 1..%d", in_words[3], SPV_MAX_IDS);

    ctx.words    = in_words;
    ctx.numWords = (uint32_t)in_numWords;
    ctx.bound    = in_words[3];

    if (!spv_index(&ctx, out_reflection))
        return 0;

    // --- Global variables ---
    for (i = 0; i < ctx.numVars; i++) {
        const uint32_t* var     = ctx.words + ctx.defs[ctx.vars[i]];
        uint32_t        storage = var[3];
        const uint32_t* pointer = spv_def(&ctx, var[1], SpvOpTypePointer, 4);
        uint32_t        pointee;
        int             ok = 1;

        if (!pointer || pointer[2] != storage)
            return spv_fail(&ctx, "variable %u does not have a matching pointer type", var[2]);
        pointee = pointer[3];

        switch (storage) {
        case SpvStorageUniform:
            if (!spv_def(&ctx, pointee, SpvOpTypeStruct, 2))
                return spv_fail(&ctx, "uniform variable %u is not a block (arrays of blocks are unsupported)", var[2]);
            if (spv_decoration(&ctx, pointee, SpvDecorationBufferBlock, NULL))
                return spv_fail(&ctx, "storage buffers are unsupported");
            if (!spv_decoration(&ctx, pointee, SpvDecorationBlock, NULL))
                return spv_fail(&ctx, "uniform variable %u is not a Block", var[2]);
            ok = spv_reflect_block(&ctx, var, pointee, out_reflection);
            break;
        case SpvStorageUniformConstant:
            ok = spv_reflect_sampler(&ctx, var, pointee, out_reflection);
            break;
        case SpvStorageInput:
            ok = spv_reflect_interface(&ctx, var, pointee, out_reflection->inputs, &out_reflection->numInputs);
            break;
        case SpvStorageOutput:
            ok = spv_reflect_interface(&ctx, var, pointee, out_reflection->outputs, &out_reflection->numOutputs);
            break;
        case SpvStoragePushConstant:
            return spv_fail(&ctx, "push constants are unsupported");
        case SpvStorageStorageBuffer:
            return spv_fail(&ctx, "storage buffers are unsupported");
        default:
            break;  // Private, Workgroup: nothing to bind
        }

        if (!ok)
            return 0;
    }

    return 1;
}



/* --- Lookup --- */

const vkSpirvMember_t* vk_spirv_find_member(const vkSpirvReflection_t* in_reflection, const char* in_name) {
    uint32_t i;

    for (i = 0; i < in_reflection->numMembers; i++) {
        if (!strcmp(in_reflection->members[i].name, in_name))
            return &in_reflection->members[i];
    }

    return NULL;
}



const vkSpirvSampler_t* vk_spirv_find_sampler(const vkSpirvReflection_t* in_reflection, const char* in_name) {
    uint32_t i;

    for (i = 0; i < in_reflection->numSamplers; i++) {
        if (!strcmp(in_reflection->samplers[i].name, in_name))
            return &in_reflection->samplers[i];
    }

    return NULL;
}



static const vkSpirvVariable_t* spv_find_variable(const vkSpirvVariable_t* in_list, uint32_t in_count, const char* in_name) {
    uint32_t i;

    for (i = 0; i < in_count; i++) {
        if (!strcmp(in_list[i].name, in_name))
            return &in_list[i];
    }

    return NULL;
}



const vkSpirvVariable_t* vk_spirv_find_input(const vkSpirvReflection_t* in_reflection, const char* in_name) {
    return spv_find_variable(in_reflection->inputs, in_reflection->numInputs, in_name);
}



const vkSpirvVariable_t* vk_spirv_find_output(const vkSpirvReflection_t* in_reflection, const char* in_name) {
    return spv_find_variable(in_reflection->outputs, in_reflection->numOutputs, in_name);
}
