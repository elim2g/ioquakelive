/*
 * vk_state.c -- the GL layer the forked back end calls: render targets,
 * dynamic state, texture units, vertex data and draws.
 *
 * Render targets are stored as GL stores them, bottom row first (clip-space
 * y is not flipped), so GL viewport, scissor and readback coordinates apply
 * unchanged; only the final present flips. Depth is remapped from GL's
 * [-1, 1] to Vulkan's [0, 1] where the projection reaches the shaders
 * (vk_program_set_uniform), which keeps depth buffer values identical to GL.
 *
 * Rendering scopes begin lazily at the first draw or clear after a target
 * change, and end at the next change, at readbacks and at present.
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_program.h"

#define VK_MAX_ATTACHMENTS (VK_MAX_COLOR_ATTACHMENTS + 1)

static struct {
    // --- Render target and the rendering scope ---
    FBO_t*   fbo;
    qboolean scope;
    int      scopeImages[VK_MAX_ATTACHMENTS];  // image slots attached in the scope
    int      numScopeImages;
    uint32_t numColorFormats;  // VkRenderingInfo's colour attachments
    uint32_t colorFormats[VK_MAX_COLOR_ATTACHMENTS];
    uint32_t depthFormat;
    uint32_t stencilFormat;
    int      depthSlot;
    int      targetWidth, targetHeight;

    // --- GL state as last set through the qgl shim (vk_qgl.c) ---
    float    clearColor[4];
    int      viewport[4];
    int      scissor[4];
    qboolean scissorTest;
    float    depthNear, depthFar;
    qboolean cullEnable;
    int      cullFace;  // GL_FRONT, GL_BACK, GL_FRONT_AND_BACK
    qboolean depthTest;
    int      depthFunc;
    qboolean depthMask;
    qboolean blendEnable;
    int      blendSrc, blendDst;
    qboolean polygonLine;
    qboolean polygonOffset;
    float    offsetFactor, offsetUnits;
    uint32_t colorMask;  // VkColorComponentFlags

    // --- Bindings ---
    shaderProgram_t* program;
    vao_t*           vao;
    image_t*         textures[VK_MAX_TMUS];
    uint32_t         texturesVersion;

    // tess data uploaded to the ring for the next draws
    qboolean     tessReady;
    VkBuffer     tessBuffers[ATTR_INDEX_COUNT];
    VkDeviceSize tessOffsets[ATTR_INDEX_COUNT];
    uint32_t     tessAttribs;
    VkBuffer     tessIndexBuffer;
    VkDeviceSize tessIndexOffset;

    // a dynamic VAO whose interleaved data was uploaded to the ring (the VAO cache)
    vao_t*       ringVao;
    VkBuffer     ringVertexBuffer;
    VkDeviceSize ringVertexOffset;
    VkBuffer     ringIndexBuffer;
    VkDeviceSize ringIndexOffset;

    // glVertexAttribPointer offsets on top of the VAO's own (vertex animation frames)
    int          extraOffsets[ATTR_INDEX_COUNT];

    // --- What the command buffer holds, valid since the frame began ---
    VkPipeline   pipeline;
    vkPipelineKey_t lastKey;            // the key s.pipeline was looked up with
    qboolean     lastKeyValid;
    VkBuffer     boundVertexBuffers[ATTR_INDEX_COUNT];
    VkDeviceSize boundVertexOffsets[ATTR_INDEX_COUNT];
    int          boundFirst, boundLast;  // the binding range bound last, or -1
    VkBuffer     boundIndexBuffer;
    VkDeviceSize boundIndexOffset;
    VkPipelineLayout pushedLayout;
    uint32_t     pushedTexturesVersion;
    VkBuffer     pushedBlockBuffer;
    VkDeviceSize pushedBlockOffset;
    qboolean     dynamicValid;
    int          appliedViewport[4];
    int          appliedScissor[4];
    qboolean     appliedScissorTest;
    float        appliedDepthNear, appliedDepthFar;
    int          appliedCull;
    qboolean     appliedDepthTest;
    qboolean     appliedDepthMask;
    int          appliedDepthFunc;
    qboolean     appliedPolygonOffset;
    float        appliedOffsetFactor, appliedOffsetUnits;

    int          defaultAttribBuffer;  // vec4(0,0,0,1) per vertex, for inputs a VAO lacks
    image_t      defaultCube;          // black (0,0,0,1), what GL samples from a unit with nothing bound
    image_t      default2D;
} s;



#define VK_DEFAULT_ATTRIB_VERTEXES 65536  // every vertex a 16-bit index can name

void vk_state_init(void) {
    vec4_t* defaults = ri.Hunk_AllocateTempMemory(VK_DEFAULT_ATTRIB_VERTEXES * sizeof(vec4_t));
    int     i;

    // GL's initial state
    Com_Memset(&s, 0, sizeof(s));
    s.depthNear = 0.0f;
    s.depthFar  = 1.0f;
    s.colorMask = 0xF;
    s.cullFace  = GL_BACK;
    s.depthFunc = GL_LESS;
    s.depthMask = qtrue;
    s.blendSrc  = GL_ONE;
    s.blendDst  = GL_ZERO;
    s.viewport[2] = s.scissor[2] = glConfig.vidWidth;   // GL starts with both covering the window
    s.viewport[3] = s.scissor[3] = glConfig.vidHeight;

    // GL's default vertex attribute (0,0,0,1), at a real stride: zero-stride bindings aren't portable
    for (i = 0; i < VK_DEFAULT_ATTRIB_VERTEXES; i++) {
        VectorSet4(defaults[i], 0.0f, 0.0f, 0.0f, 1.0f);
    }
    s.defaultAttribBuffer = vk_buffer_create_static(defaults, VK_DEFAULT_ATTRIB_VERTEXES * sizeof(vec4_t), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    ri.Hunk_FreeTempMemory(defaults);

    Q_strncpyz(s.defaultCube.imgName, "*vkdefaultcube", sizeof(s.defaultCube.imgName));
    s.defaultCube.internalFormat = GL_RGBA8;
    s.defaultCube.flags          = IMGFLAG_CUBEMAP | IMGFLAG_CLAMPTOEDGE;
    vk_image_alloc(&s.defaultCube, 1, 1, 1, GL_RGBA8, VK_IMAGE_CUBE);

    Q_strncpyz(s.default2D.imgName, "*vkdefault2d", sizeof(s.default2D.imgName));
    s.default2D.internalFormat = GL_RGBA8;
    s.default2D.flags          = IMGFLAG_CLAMPTOEDGE;
    vk_image_alloc(&s.default2D, 1, 1, 1, GL_RGBA8, 0);

    for (i = 0; i < 6; i++) {
        static const byte black[4] = {0, 0, 0, 255};

        vk_image_upload(&s.defaultCube, i, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 0, black);
        if (i == 0) {
            vk_image_upload(&s.default2D, 0, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 0, black);
        }
    }
}



void vk_state_shutdown(void) {
    if (s.defaultAttribBuffer) {
        vk_buffer_release(s.defaultAttribBuffer);
    }
    Com_Memset(&s, 0, sizeof(s));
}



/* A new command buffer holds no state: everything must be set again. */
void vk_state_frame_begun(void) {
    s.scope         = qfalse;
    s.pipeline      = VK_NULL_HANDLE;
    s.lastKeyValid  = qfalse;
    s.boundFirst    = -1;
    s.boundLast     = -1;
    s.boundIndexBuffer = VK_NULL_HANDLE;
    s.pushedLayout  = VK_NULL_HANDLE;
    s.dynamicValid  = qfalse;
    s.tessReady     = qfalse;
    s.ringVao       = NULL;
}



/* Ends the rendering scope and returns its attachments to their resting layouts. */
void vk_state_end_scope(void) {
    VkCommandBuffer cmd;
    int             i;

    if (!s.scope) {
        return;
    }

    cmd = vk_frame_cmd();
    vkCmdEndRendering(cmd);

    for (i = 0; i < s.numScopeImages; i++) {
        vk_image_transition(cmd, s.scopeImages[i], vk_image_resting_layout(&vk_images[s.scopeImages[i]]));
    }

    s.scope          = qfalse;
    s.numScopeImages = 0;
}



void vk_bind_fbo(FBO_t* in_fbo) {
    if (s.fbo == in_fbo) {
        return;
    }

    vk_state_end_scope();
    s.fbo = in_fbo;
}



/* The image slot behind a colour attachment, or 0. */
int vk_fbo_color_slot(const FBO_t* in_fbo, int in_index) {
    if (in_fbo->colorImage[in_index]) {
        return in_fbo->colorImage[in_index]->texnum;
    }
    return in_fbo->colorBuffers[in_index];
}



int vk_fbo_depth_slot(const FBO_t* in_fbo) {
    if (in_fbo->depthImage) {
        return in_fbo->depthImage->texnum;
    }
    if (in_fbo->packedDepthStencilBuffer) {
        return in_fbo->packedDepthStencilBuffer;
    }
    return in_fbo->depthBuffer;
}



static void vk_begin_scope(void) {
    VkRenderingAttachmentInfo colors[VK_MAX_COLOR_ATTACHMENTS];
    VkRenderingAttachmentInfo depth = {0};
    VkRenderingAttachmentInfo stencil = {0};
    VkRenderingInfo           rendering = {0};
    VkCommandBuffer           cmd;
    FBO_t*                    fbo = s.fbo ? s.fbo : tr.renderFbo;
    int                       i, slot;

    if (s.scope) {
        return;
    }
    if (!fbo) {
        ri.Error(ERR_DROP, "Vulkan: draw with no render target");
    }

    cmd = vk_frame_cmd();
    Com_Memset(colors, 0, sizeof(colors));

    s.numScopeImages  = 0;
    s.numColorFormats = 0;
    s.depthFormat     = VK_FORMAT_UNDEFINED;
    s.stencilFormat   = VK_FORMAT_UNDEFINED;
    s.depthSlot       = 0;
    s.targetWidth     = fbo->width;
    s.targetHeight    = fbo->height;

    for (i = 0; i < VK_MAX_COLOR_ATTACHMENTS; i++) {
        vkImage_t* image;

        slot = vk_fbo_color_slot(fbo, i);
        if (!slot) {
            break;
        }

        image = &vk_images[slot];
        vk_image_transition(cmd, slot, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        colors[i].sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colors[i].imageView   = image->cube ? image->faceViews[fbo->colorFace[i]] : image->view;
        colors[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colors[i].loadOp      = VK_ATTACHMENT_LOAD_OP_LOAD;
        colors[i].storeOp     = VK_ATTACHMENT_STORE_OP_STORE;

        s.colorFormats[s.numColorFormats++] = image->format;
        s.scopeImages[s.numScopeImages++]   = slot;
    }

    slot = vk_fbo_depth_slot(fbo);
    if (slot) {
        vkImage_t* image = &vk_images[slot];

        vk_image_transition(cmd, slot, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

        depth.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth.imageView   = image->view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp      = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
        s.depthFormat     = image->format;
        s.depthSlot       = slot;

        if (image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
            stencil          = depth;
            s.stencilFormat  = image->format;
        }

        s.scopeImages[s.numScopeImages++] = slot;
    }

    rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent.width  = fbo->width;
    rendering.renderArea.extent.height = fbo->height;
    rendering.layerCount           = 1;
    rendering.colorAttachmentCount = s.numColorFormats;
    rendering.pColorAttachments    = colors;
    rendering.pDepthAttachment     = s.depthSlot ? &depth : NULL;
    rendering.pStencilAttachment   = s.stencilFormat ? &stencil : NULL;
    vkCmdBeginRendering(cmd, &rendering);

    s.scope        = qtrue;
    s.dynamicValid = qfalse;  // viewport and scissor are clamped per target
    s.texturesVersion++;      // which images can be sampled depends on what is attached
}



void vk_viewport(int in_x, int in_y, int in_width, int in_height) {
    s.viewport[0] = in_x;
    s.viewport[1] = in_y;
    s.viewport[2] = in_width;
    s.viewport[3] = in_height;
}



void vk_scissor(int in_x, int in_y, int in_width, int in_height) {
    s.scissor[0] = in_x;
    s.scissor[1] = in_y;
    s.scissor[2] = in_width;
    s.scissor[3] = in_height;
}



void vk_depth_range(float in_near, float in_far) {
    s.depthNear = in_near;
    s.depthFar  = in_far;
}



void vk_clear_color(float in_r, float in_g, float in_b, float in_a) {
    s.clearColor[0] = in_r;
    s.clearColor[1] = in_g;
    s.clearColor[2] = in_b;
    s.clearColor[3] = in_a;
}



void vk_color_mask(qboolean in_r, qboolean in_g, qboolean in_b, qboolean in_a) {
    s.colorMask = (in_r ? VK_COLOR_COMPONENT_R_BIT : 0) | (in_g ? VK_COLOR_COMPONENT_G_BIT : 0) | (in_b ? VK_COLOR_COMPONENT_B_BIT : 0) | (in_a ? VK_COLOR_COMPONENT_A_BIT : 0);
}



/* glEnable / glDisable for the capabilities renderergl2 uses. */
void vk_gl_enable(int in_cap, qboolean in_enable) {
    switch (in_cap) {
        case GL_CULL_FACE:
            s.cullEnable = in_enable;
            break;
        case GL_DEPTH_TEST:
            s.depthTest = in_enable;
            break;
        case GL_BLEND:
            s.blendEnable = in_enable;
            break;
        case GL_POLYGON_OFFSET_FILL:
            s.polygonOffset = in_enable;
            break;
        case GL_SCISSOR_TEST:
            s.scissorTest = in_enable;
            break;
        case GL_DEPTH_CLAMP:              // only sun-shadow and cubemap passes ask for it
        case GL_TEXTURE_CUBE_MAP_SEAMLESS:  // always on in Vulkan
        case GL_STENCIL_TEST:             // stencil passes (r_measureOverdraw, stencil shadows) aren't supported
            break;
        default:
            ri.Error(ERR_DROP, "Vulkan: glEnable/glDisable of unsupported capability 0x%x", (unsigned)in_cap);
    }
}



void vk_gl_depth_func(int in_func) {
    s.depthFunc = in_func;
}



void vk_gl_depth_mask(qboolean in_mask) {
    s.depthMask = in_mask;
}



void vk_gl_blend_func(int in_src, int in_dst) {
    s.blendSrc = in_src;
    s.blendDst = in_dst;
}



void vk_gl_cull_face(int in_face) {
    s.cullFace = in_face;
}



void vk_gl_polygon_mode(int in_mode) {
    s.polygonLine = in_mode == GL_LINE;
}



void vk_gl_polygon_offset(float in_factor, float in_units) {
    s.offsetFactor = in_factor;
    s.offsetUnits  = in_units;
}



/* The render target glReadPixels and glCopyTexSubImage2D read from. */
FBO_t* vk_current_fbo(void) {
    return s.fbo ? s.fbo : tr.renderFbo;
}



/* The scissor rectangle (the whole target with the scissor test off) clamped to the target. */
static VkRect2D vk_clamped_scissor(void) {
    VkRect2D rect;
    int      x0 = s.scissorTest ? MAX(s.scissor[0], 0) : 0;
    int      y0 = s.scissorTest ? MAX(s.scissor[1], 0) : 0;
    int      x1 = s.scissorTest ? MIN(s.scissor[0] + s.scissor[2], s.targetWidth) : s.targetWidth;
    int      y1 = s.scissorTest ? MIN(s.scissor[1] + s.scissor[3], s.targetHeight) : s.targetHeight;

    rect.offset.x      = x0;
    rect.offset.y      = y0;
    rect.extent.width  = x1 > x0 ? x1 - x0 : 0;
    rect.extent.height = y1 > y0 ? y1 - y0 : 0;

    return rect;
}



/* glClear: the attachments named by in_glBits, inside the scissor rectangle. */
void vk_clear(int in_glBits) {
    VkClearAttachment attachments[VK_MAX_ATTACHMENTS];
    VkClearRect       rect = {0};
    uint32_t          count = 0;
    uint32_t          i;

    vk_begin_scope();

    rect.rect       = vk_clamped_scissor();
    rect.layerCount = 1;
    if (!rect.rect.extent.width || !rect.rect.extent.height) {
        return;
    }

    if (in_glBits & GL_COLOR_BUFFER_BIT) {
        for (i = 0; i < s.numColorFormats; i++) {
            attachments[count].aspectMask      = VK_IMAGE_ASPECT_COLOR_BIT;
            attachments[count].colorAttachment = i;
            Com_Memcpy(attachments[count].clearValue.color.float32, s.clearColor, sizeof(s.clearColor));
            count++;
        }
    }

    if (s.depthSlot && (in_glBits & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT))) {
        VkImageAspectFlags aspect = 0;

        if (in_glBits & GL_DEPTH_BUFFER_BIT) {
            aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
        }
        if ((in_glBits & GL_STENCIL_BUFFER_BIT) && s.stencilFormat) {
            aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }

        if (aspect) {
            attachments[count].aspectMask                      = aspect;
            attachments[count].colorAttachment                 = 0;
            attachments[count].clearValue.depthStencil.depth   = 1.0f;
            attachments[count].clearValue.depthStencil.stencil = 0;
            count++;
        }
    }

    if (count) {
        vkCmdClearAttachments(vk_frame_cmd(), count, attachments, 1, &rect);
    }
}



void vk_bind_texture(int in_tmu, image_t* in_image) {
    if (in_tmu < 0 || in_tmu >= VK_MAX_TMUS || s.textures[in_tmu] == in_image) {
        return;
    }

    s.textures[in_tmu] = in_image;
    s.texturesVersion++;
}



void vk_unbind_textures(void) {
    Com_Memset(s.textures, 0, sizeof(s.textures));
    s.texturesVersion++;
}



void vk_bind_vao(vao_t* in_vao) {
    if (s.vao != in_vao) {
        Com_Memset(s.extraOffsets, 0, sizeof(s.extraOffsets));
    }
    s.vao = in_vao;
}



/* What glVertexAttribPointer with an offset into the bound VAO's buffer did. */
void vk_vertex_attrib_offset(int in_attribIndex, int in_extraOffset) {
    s.extraOffsets[in_attribIndex] = in_extraOffset;
}



/* Interleaved vertexes and indexes of a dynamic VAO, copied to the frame ring for the next draws. */
void vk_upload_vao_data(vao_t* in_vao, const void* in_vertexes, int in_vertexesSize, const void* in_indexes, int in_indexesSize) {
    void* dst;

    dst = vk_ring_alloc(in_vertexesSize, 16, &s.ringVertexBuffer, &s.ringVertexOffset);
    Com_Memcpy(dst, in_vertexes, in_vertexesSize);
    dst = vk_ring_alloc(in_indexesSize, 4, &s.ringIndexBuffer, &s.ringIndexOffset);
    Com_Memcpy(dst, in_indexes, in_indexesSize);

    s.ringVao = in_vao;
}



void vk_bind_program(shaderProgram_t* in_program) {
    s.program = in_program;
}



/*
 * Copies tess's enabled attribute arrays and indexes into the frame ring; the
 * next draws read them there. Mirrors RB_UpdateTessVao.
 */
void vk_upload_tess(uint32_t in_attribBits) {
    int i;

    if (tess.numVertexes <= 0 || tess.numIndexes <= 0) {
        return;
    }

    s.tessAttribs = 0;
    for (i = 0; i < ATTR_INDEX_COUNT; i++) {
        vaoAttrib_t* attrib = &tess.vao->attribs[i];
        VkDeviceSize size;
        void*        dst;

        if (!(in_attribBits & (1u << i)) || !attrib->enabled) {
            continue;
        }

        size = (VkDeviceSize)tess.numVertexes * attrib->stride;
        dst  = vk_ring_alloc(size, 16, &s.tessBuffers[i], &s.tessOffsets[i]);
        Com_Memcpy(dst, tess.attribPointers[i], size);
        s.tessAttribs |= 1u << i;
    }

    {
        VkDeviceSize size = (VkDeviceSize)tess.numIndexes * sizeof(glIndex_t);
        void*        dst = vk_ring_alloc(size, 4, &s.tessIndexBuffer, &s.tessIndexOffset);

        Com_Memcpy(dst, tess.indexes, size);
    }

    s.tessReady = qtrue;
}



static VkFormat vk_attrib_format(const vaoAttrib_t* in_attrib) {
    int count = in_attrib->count;

    switch (in_attrib->type) {
        case GL_FLOAT:
            switch (count) {
                case 1:  return VK_FORMAT_R32_SFLOAT;
                case 2:  return VK_FORMAT_R32G32_SFLOAT;
                case 3:  return VK_FORMAT_R32G32B32_SFLOAT;
                default: return VK_FORMAT_R32G32B32A32_SFLOAT;
            }
        case GL_HALF_FLOAT:
            switch (count) {
                case 1:  return VK_FORMAT_R16_SFLOAT;
                case 2:  return VK_FORMAT_R16G16_SFLOAT;
                default: return VK_FORMAT_R16G16B16A16_SFLOAT;
            }
        case GL_SHORT:
            if (count == 2) {
                return in_attrib->normalized ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_SSCALED;
            }
            return in_attrib->normalized ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_SSCALED;
        case GL_UNSIGNED_SHORT:
            if (count == 2) {
                return in_attrib->normalized ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R16G16_USCALED;
            }
            return in_attrib->normalized ? VK_FORMAT_R16G16B16A16_UNORM : VK_FORMAT_R16G16B16A16_USCALED;
        case GL_UNSIGNED_BYTE:
            return in_attrib->normalized ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_USCALED;
        case GL_BYTE:
            return in_attrib->normalized ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R8G8B8A8_SSCALED;
        default:
            ri.Error(ERR_DROP, "Vulkan: unsupported vertex attribute type 0x%x", in_attrib->type);
            return VK_FORMAT_UNDEFINED;
    }
}



/* Binds a buffer for every vertex input the program reads and fills the formats into the key. */
static void vk_bind_vertex_inputs(VkCommandBuffer in_cmd, const vkProgram_t* in_program, vkPipelineKey_t* io_key) {
    VkBuffer     buffers[ATTR_INDEX_COUNT];
    VkDeviceSize offsets[ATTR_INDEX_COUNT];
    qboolean     fromTess = s.vao == tess.vao;
    qboolean     fromRing = s.vao == s.ringVao;
    int          first = -1, last = -1;
    int          i;

    for (i = 0; i < ATTR_INDEX_COUNT; i++) {
        const vaoAttrib_t* attrib = &s.vao->attribs[i];
        qboolean           present;

        buffers[i] = vk_buffers[s.defaultAttribBuffer].buffer;
        offsets[i] = 0;

        if (!(in_program->attribMask & (1u << i))) {
            continue;
        }

        if (first < 0) {
            first = i;
        }
        last = i;

        if (fromTess) {
            present = (s.tessAttribs & (1u << i)) != 0;
        } else {
            present = attrib->enabled && (s.vao->vertexesVBO || fromRing);
        }
        if (present) {
            io_key->vertexFormats[i] = vk_attrib_format(attrib);
            io_key->vertexStrides[i] = attrib->stride;
            if (fromTess) {
                buffers[i] = s.tessBuffers[i];
                offsets[i] = s.tessOffsets[i];
            } else if (fromRing) {
                buffers[i] = s.ringVertexBuffer;
                offsets[i] = s.ringVertexOffset + attrib->offset;
            } else {
                buffers[i] = vk_buffers[s.vao->vertexesVBO].buffer;
                offsets[i] = attrib->offset + s.extraOffsets[i];
            }
        } else {
            io_key->vertexFormats[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            io_key->vertexStrides[i] = sizeof(vec4_t);
        }
    }

    // the command buffer keeps bindings across draws and pipelines: rebind only what changed
    if (first >= 0 && (first != s.boundFirst || last != s.boundLast || memcmp(buffers + first, s.boundVertexBuffers + first, (last - first + 1) * sizeof(VkBuffer)) || memcmp(offsets + first, s.boundVertexOffsets + first, (last - first + 1) * sizeof(VkDeviceSize)))) {
        vkCmdBindVertexBuffers(in_cmd, first, last - first + 1, buffers + first, offsets + first);
        Com_Memcpy(s.boundVertexBuffers + first, buffers + first, (last - first + 1) * sizeof(VkBuffer));
        Com_Memcpy(s.boundVertexOffsets + first, offsets + first, (last - first + 1) * sizeof(VkDeviceSize));
        s.boundFirst = first;
        s.boundLast  = last;
    }
}



static VkCompareOp vk_depth_compare(int in_func) {
    switch (in_func) {
        case GL_NEVER:    return VK_COMPARE_OP_NEVER;
        case GL_LESS:     return VK_COMPARE_OP_LESS;
        case GL_EQUAL:    return VK_COMPARE_OP_EQUAL;
        case GL_GREATER:  return VK_COMPARE_OP_GREATER;
        case GL_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
        case GL_GEQUAL:   return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case GL_ALWAYS:   return VK_COMPARE_OP_ALWAYS;
        case GL_LEQUAL:
        default:          return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}



static void vk_apply_dynamic_state(VkCommandBuffer in_cmd) {
    int cull = s.cullEnable ? s.cullFace : 0;

    if (!s.dynamicValid || memcmp(s.appliedViewport, s.viewport, sizeof(s.viewport)) || s.appliedDepthNear != s.depthNear || s.appliedDepthFar != s.depthFar) {
        VkViewport viewport;

        viewport.x        = (float)s.viewport[0];
        viewport.y        = (float)s.viewport[1];
        viewport.width    = (float)MAX(s.viewport[2], 1);
        viewport.height   = (float)MAX(s.viewport[3], 1);
        viewport.minDepth = s.depthNear;
        viewport.maxDepth = s.depthFar;
        vkCmdSetViewport(in_cmd, 0, 1, &viewport);

        Com_Memcpy(s.appliedViewport, s.viewport, sizeof(s.viewport));
        s.appliedDepthNear = s.depthNear;
        s.appliedDepthFar  = s.depthFar;
    }

    if (!s.dynamicValid || memcmp(s.appliedScissor, s.scissor, sizeof(s.scissor)) || s.appliedScissorTest != s.scissorTest) {
        VkRect2D rect = vk_clamped_scissor();

        vkCmdSetScissor(in_cmd, 0, 1, &rect);
        Com_Memcpy(s.appliedScissor, s.scissor, sizeof(s.scissor));
        s.appliedScissorTest = s.scissorTest;
    }

    if (!s.dynamicValid || s.appliedCull != cull) {
        VkCullModeFlags mode = VK_CULL_MODE_NONE;

        if (cull == GL_FRONT) {
            mode = VK_CULL_MODE_FRONT_BIT;
        } else if (cull == GL_BACK) {
            mode = VK_CULL_MODE_BACK_BIT;
        } else if (cull == GL_FRONT_AND_BACK) {
            mode = VK_CULL_MODE_FRONT_AND_BACK;
        }
        vkCmdSetCullMode(in_cmd, mode);
        s.appliedCull = cull;
    }

    // GL writes depth only with the depth test on
    if (!s.dynamicValid || s.appliedDepthTest != s.depthTest || s.appliedDepthMask != s.depthMask || s.appliedDepthFunc != s.depthFunc) {
        vkCmdSetDepthTestEnable(in_cmd, s.depthTest);
        vkCmdSetDepthWriteEnable(in_cmd, s.depthTest && s.depthMask);
        vkCmdSetDepthCompareOp(in_cmd, vk_depth_compare(s.depthFunc));
        s.appliedDepthTest = s.depthTest;
        s.appliedDepthMask = s.depthMask;
        s.appliedDepthFunc = s.depthFunc;
    }

    if (!s.dynamicValid || s.appliedPolygonOffset != s.polygonOffset || s.appliedOffsetFactor != s.offsetFactor || s.appliedOffsetUnits != s.offsetUnits) {
        vkCmdSetDepthBiasEnable(in_cmd, s.polygonOffset);
        vkCmdSetDepthBias(in_cmd, s.offsetUnits, 0.0f, s.offsetFactor);
        s.appliedPolygonOffset = s.polygonOffset;
        s.appliedOffsetFactor  = s.offsetFactor;
        s.appliedOffsetUnits   = s.offsetUnits;
    }

    if (!s.dynamicValid) {
        // the y axis isn't flipped, so GL's counter-clockwise front faces are clockwise here
        vkCmdSetFrontFace(in_cmd, VK_FRONT_FACE_CLOCKWISE);
        vkCmdSetLineWidth(in_cmd, 1.0f);
    }

    s.dynamicValid = qtrue;
}



/*
 * The image a sampler reads: what its unit holds, or black (0,0,0,1) when that
 * is nothing, the wrong kind (2D for a cube sampler) or an attachment of the
 * open rendering scope, which can't be sampled while it is being written.
 */
static image_t* vk_texture_for_sampler(const vkProgramSampler_t* in_sampler) {
    image_t* image = s.textures[in_sampler->tmu];
    int      i;

    if (image && image->texnum && vk_images[image->texnum].cube == in_sampler->cube) {
        for (i = 0; i < s.numScopeImages && s.scopeImages[i] != (int)image->texnum; i++)
            ;
        if (!s.scope || i == s.numScopeImages) {
            return image;
        }
    }

    return in_sampler->cube ? &s.defaultCube : &s.default2D;
}



/* An image_t's Vulkan image changed (vk_image_alloc/free): pushed descriptors may name the old one. */
void vk_state_textures_changed(void) {
    s.texturesVersion++;
}



static VkSampler vk_sampler_for_image(const image_t* in_image) {
    qboolean clamp = (in_image->flags & IMGFLAG_CLAMPTOEDGE) != 0;

    // formats that can't be filtered linearly (R32F on some devices) are sampled nearest
    if (!vk_images[in_image->texnum].linearFilter) {
        if (in_image->flags & IMGFLAG_MIPMAP) {
            return vk_image_sampler(GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, clamp, 1.0f, VK_LOD_CLAMP_NONE);
        }
        return vk_image_sampler(GL_NEAREST, GL_NEAREST, clamp, 1.0f, 0.0f);
    }

    switch (in_image->internalFormat) {
        case GL_DEPTH_COMPONENT:
        case GL_DEPTH_COMPONENT16_ARB:
        case GL_DEPTH_COMPONENT24_ARB:
        case GL_DEPTH_COMPONENT32_ARB:
            return vk_image_sampler(GL_NEAREST, GL_NEAREST, clamp, 1.0f, 0.0f);
        default:
            break;
    }

    if (in_image->flags & IMGFLAG_MIPMAP) {
        float aniso = (r_ext_texture_filter_anisotropic->integer && r_ext_max_anisotropy) ? r_ext_max_anisotropy->value : 1.0f;

        return vk_image_sampler(gl_filter_min, gl_filter_max, clamp, aniso, VK_LOD_CLAMP_NONE);
    }

    return vk_image_sampler(GL_LINEAR, GL_LINEAR, clamp, 1.0f, 0.0f);
}



/* Pushes the program's uniform block and samplers when anything they hold has changed. */
static void vk_push_descriptors(VkCommandBuffer in_cmd, vkProgram_t* in_program) {
    VkWriteDescriptorSet   writes[VK_PROGRAM_MAX_SAMPLERS + 1];
    VkDescriptorImageInfo  imageInfos[VK_PROGRAM_MAX_SAMPLERS];
    VkDescriptorBufferInfo bufferInfo;
    uint32_t               numWrites = 0;
    uint32_t               i;

    // a changed block goes into the ring once; unchanged blocks reuse their last copy this frame
    if (in_program->blockSize && (in_program->dirty || in_program->uploadedFrame != vk.frameNumber)) {
        VkDeviceSize align = vk.deviceProperties.limits.minUniformBufferOffsetAlignment;
        void*        dst = vk_ring_alloc(in_program->blockSize, align, &in_program->uploadedBuffer, &in_program->uploadedOffset);

        Com_Memcpy(dst, in_program->block, in_program->blockSize);
        in_program->dirty         = qfalse;
        in_program->uploadedFrame = vk.frameNumber;
    }

    if (s.pushedLayout == in_program->layout && s.pushedTexturesVersion == s.texturesVersion && !in_program->samplersDirty && (!in_program->blockSize || (s.pushedBlockBuffer == in_program->uploadedBuffer && s.pushedBlockOffset == in_program->uploadedOffset))) {
        return;
    }

    Com_Memset(writes, 0, sizeof(writes));

    if (in_program->blockSize) {
        bufferInfo.buffer = in_program->uploadedBuffer;
        bufferInfo.offset = in_program->uploadedOffset;
        bufferInfo.range  = in_program->blockSize;

        writes[numWrites].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[numWrites].dstBinding      = in_program->blockBinding;
        writes[numWrites].descriptorCount = 1;
        writes[numWrites].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[numWrites].pBufferInfo     = &bufferInfo;
        numWrites++;
    }

    for (i = 0; i < in_program->numSamplers; i++) {
        const vkProgramSampler_t* sampler = &in_program->samplers[i];
        image_t*                  image = vk_texture_for_sampler(sampler);
        vkImage_t*                vkImage = &vk_images[image->texnum];

        imageInfos[i].sampler     = vk_sampler_for_image(image);
        imageInfos[i].imageView   = vkImage->view;
        imageInfos[i].imageLayout = vk_image_resting_layout(vkImage);

        writes[numWrites].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[numWrites].dstBinding      = sampler->binding;
        writes[numWrites].descriptorCount = 1;
        writes[numWrites].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[numWrites].pImageInfo      = &imageInfos[i];
        numWrites++;
    }

    if (numWrites) {
        vkCmdPushDescriptorSetKHR(in_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, in_program->layout, 0, numWrites, writes);
        vk_stats_count(VK_STATS_DESCRIPTOR_PUSHES);
    }

    s.pushedLayout          = in_program->layout;
    s.pushedTexturesVersion = s.texturesVersion;
    s.pushedBlockBuffer     = in_program->uploadedBuffer;
    s.pushedBlockOffset     = in_program->uploadedOffset;
    in_program->samplersDirty = qfalse;
}



/* glDrawElements for the bound program, VAO (or uploaded tess data) and state. */
void vk_draw_elements(int in_numIndexes, int in_firstIndex, int in_baseVertex) {
    vkPipelineKey_t key;
    vkProgram_t*    program;
    VkCommandBuffer cmd;
    VkPipeline      pipeline;
    uint32_t        i;

    if (!s.program || !s.program->program || !s.vao || in_numIndexes <= 0) {
        return;
    }
    if (s.vao == tess.vao && !s.tessReady) {
        return;
    }

    program = &vk_programs[s.program->program];

    vk_begin_scope();
    cmd = vk_frame_cmd();

    Com_Memset(&key, 0, sizeof(key));
    key.program         = s.program->program;
    key.blendEnable     = s.blendEnable;
    key.blendSrc        = s.blendEnable ? s.blendSrc : 0;
    key.blendDst        = s.blendEnable ? s.blendDst : 0;
    key.colorMask       = s.colorMask;
    key.polygonLine     = s.polygonLine;
    key.numColorFormats = s.numColorFormats;
    for (i = 0; i < s.numColorFormats; i++) {
        key.colorFormats[i] = s.colorFormats[i];
    }
    key.depthFormat   = s.depthFormat;
    key.stencilFormat = s.stencilFormat;

    vk_bind_vertex_inputs(cmd, program, &key);

    // consecutive draws mostly share their state: skip the cache lookup then
    if (s.lastKeyValid && !memcmp(&key, &s.lastKey, sizeof(key))) {
        pipeline = s.pipeline;
    } else {
        pipeline       = vk_pipeline_get(&key);
        s.lastKey      = key;
        s.lastKeyValid = qtrue;
    }
    if (pipeline != s.pipeline) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vk_stats_count(VK_STATS_PIPELINE_BINDS);
        s.pipeline = pipeline;
    }

    vk_apply_dynamic_state(cmd);
    vk_push_descriptors(cmd, program);

    {
        VkBuffer     indexBuffer = vk_buffers[s.vao->indexesIBO].buffer;
        VkDeviceSize indexOffset = 0;

        if (s.vao == tess.vao) {
            indexBuffer = s.tessIndexBuffer;
            indexOffset = s.tessIndexOffset;
        } else if (s.vao == s.ringVao) {
            indexBuffer = s.ringIndexBuffer;
            indexOffset = s.ringIndexOffset;
        }
        if (indexBuffer != s.boundIndexBuffer || indexOffset != s.boundIndexOffset) {
            vkCmdBindIndexBuffer(cmd, indexBuffer, indexOffset, VK_INDEX_TYPE_UINT16);
            s.boundIndexBuffer = indexBuffer;
            s.boundIndexOffset = indexOffset;
        }
    }

    vkCmdDrawIndexed(cmd, in_numIndexes, 1, in_firstIndex, in_baseVertex, 0);
    vk_stats_count(VK_STATS_DRAWS);
}



/*
 * glReadPixels on an FBO's first colour attachment (or its depth with
 * GL_DEPTH_COMPONENT), bottom row first as GL returns it. Waits for the GPU.
 */
void vk_read_pixels(FBO_t* in_fbo, int in_x, int in_y, int in_width, int in_height, int in_glFormat, byte* out_pixels) {
    VkBufferCreateInfo      bufferInfo = {0};
    VmaAllocationCreateInfo allocInfo = {0};
    VmaAllocationInfo       info;
    VkBuffer                buffer;
    VmaAllocation           allocation;
    VkBufferImageCopy       region = {0};
    VkCommandBuffer         cmd;
    FBO_t*                  fbo = in_fbo ? in_fbo : tr.renderFbo;
    qboolean                depth = in_glFormat == GL_DEPTH_COMPONENT;
    int                     slot = depth ? vk_fbo_depth_slot(fbo) : vk_fbo_color_slot(fbo, 0);
    vkImage_t*              image = &vk_images[slot];
    VkImageLayout           resting;
    int                     texel, row, x0, y0, width, height;
    int                     outTexel = depth ? 4 : (in_glFormat == GL_RGB ? 3 : 4);
    const byte*             src;

    if (in_width <= 0 || in_height <= 0) {
        return;
    }

    // what lies outside the target reads as zero (GL leaves it undefined)
    Com_Memset(out_pixels, 0, (size_t)in_width * in_height * outTexel);
    if (!slot) {
        return;
    }
    x0     = MAX(in_x, 0);
    y0     = MAX(in_y, 0);
    width  = MIN(in_x + in_width, (int)image->width) - x0;
    height = MIN(in_y + in_height, (int)image->height) - y0;
    if (width <= 0 || height <= 0) {
        return;
    }

    // GL's readbacks here are 8-bit colour (screenshots, video) and float depth (flares)
    if (!depth && image->format != VK_FORMAT_R8G8B8A8_UNORM && image->format != VK_FORMAT_R8G8B8A8_SRGB && image->format != VK_FORMAT_B8G8R8A8_UNORM) {
        ri.Printf(PRINT_WARNING, "Vulkan: can't read back colour format %d\n", (int)image->format);
        return;
    }

    vk_state_end_scope();
    cmd = vk_frame_cmd();

    texel = 4;

    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size  = (VkDeviceSize)width * height * texel;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    allocInfo.usage  = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags  = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VK_CHECK(vmaCreateBuffer(vk.allocator, &bufferInfo, &allocInfo, &buffer, &allocation, &info));

    resting = image->layout;
    vk_image_transition(cmd, slot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    region.imageSubresource.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x               = x0;
    region.imageOffset.y               = y0;
    region.imageExtent.width           = width;
    region.imageExtent.height          = height;
    region.imageExtent.depth           = 1;
    vkCmdCopyImageToBuffer(cmd, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);

    vk_image_transition(cmd, slot, resting == VK_IMAGE_LAYOUT_UNDEFINED ? vk_image_resting_layout(image) : resting);
    vk_memory_barrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

    // run everything recorded so far and wait for it
    vk_frame_discard();
    vk_wait_idle();
    vmaInvalidateAllocation(vk.allocator, allocation, 0, VK_WHOLE_SIZE);

    src = info.pMappedData;
    for (row = 0; row < height; row++) {
        const byte* line = src + (size_t)row * width * texel;
        byte*       out = out_pixels + ((size_t)(y0 - in_y + row) * in_width + (x0 - in_x)) * outTexel;
        int         x;

        if (depth) {
            Com_Memcpy(out, line, (size_t)width * 4);
            continue;
        }

        for (x = 0; x < width; x++) {
            const byte* p = line + x * texel;
            byte        r = p[0], g = p[1], b = p[2], a = p[3];

            if (image->format == VK_FORMAT_B8G8R8A8_UNORM) {
                r = p[2];
                b = p[0];
            }
            if (in_glFormat == GL_RGB) {
                out[x * 3 + 0] = r;
                out[x * 3 + 1] = g;
                out[x * 3 + 2] = b;
            } else {
                out[x * 4 + 0] = r;
                out[x * 4 + 1] = g;
                out[x * 4 + 2] = b;
                out[x * 4 + 3] = a;
            }
        }
    }

    vmaDestroyBuffer(vk.allocator, buffer, allocation);
}



/* glBlitFramebuffer between FBOs' first colour attachments (and/or depth). */
void vk_blit_fbo(FBO_t* in_src, const int in_srcBox[4], FBO_t* in_dst, const int in_dstBox[4], int in_glBuffers, int in_glFilter) {
    VkCommandBuffer cmd;
    FBO_t*          src = in_src ? in_src : tr.renderFbo;
    FBO_t*          dst = in_dst ? in_dst : tr.renderFbo;
    int             pass;

    if (src == dst) {
        return;
    }

    vk_state_end_scope();
    cmd = vk_frame_cmd();

    for (pass = 0; pass < 2; pass++) {
        qboolean    depth = pass == 1;
        int         srcSlot, dstSlot;
        VkImageBlit blit = {0};
        int         sx0 = 0, sy0 = 0, sw, sh, dx0 = 0, dy0 = 0, dw, dh;

        if (!depth && !(in_glBuffers & GL_COLOR_BUFFER_BIT)) {
            continue;
        }
        if (depth && !(in_glBuffers & GL_DEPTH_BUFFER_BIT)) {
            continue;
        }

        srcSlot = depth ? vk_fbo_depth_slot(src) : vk_fbo_color_slot(src, 0);
        dstSlot = depth ? vk_fbo_depth_slot(dst) : vk_fbo_color_slot(dst, 0);
        if (!srcSlot || !dstSlot) {
            continue;
        }

        sw = src->width;
        sh = src->height;
        dw = dst->width;
        dh = dst->height;
        if (in_srcBox) {
            sx0 = in_srcBox[0];
            sy0 = in_srcBox[1];
            sw  = in_srcBox[2];
            sh  = in_srcBox[3];
        }
        if (in_dstBox) {
            dx0 = in_dstBox[0];
            dy0 = in_dstBox[1];
            dw  = in_dstBox[2];
            dh  = in_dstBox[3];
        }

        vk_image_transition(cmd, srcSlot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_image_transition(cmd, dstSlot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

        blit.srcSubresource.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.dstSubresource            = blit.srcSubresource;
        blit.srcOffsets[0].x           = sx0;
        blit.srcOffsets[0].y           = sy0;
        blit.srcOffsets[1].x           = sx0 + sw;
        blit.srcOffsets[1].y           = sy0 + sh;
        blit.srcOffsets[1].z           = 1;
        blit.dstOffsets[0].x           = dx0;
        blit.dstOffsets[0].y           = dy0;
        blit.dstOffsets[1].x           = dx0 + dw;
        blit.dstOffsets[1].y           = dy0 + dh;
        blit.dstOffsets[1].z           = 1;
        vkCmdBlitImage(cmd, vk_images[srcSlot].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk_images[dstSlot].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, (depth || in_glFilter == GL_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

        vk_image_transition(cmd, srcSlot, vk_image_resting_layout(&vk_images[srcSlot]));
        vk_image_transition(cmd, dstSlot, vk_image_resting_layout(&vk_images[dstSlot]));
    }
}



/* An attachment of in_fbo changed: rendering to it must begin again to see it. */
void vk_fbo_attachments_changed(FBO_t* in_fbo) {
    if (s.scope && (s.fbo ? s.fbo : tr.renderFbo) == in_fbo) {
        vk_state_end_scope();
    }
}



/* Every dynamic state a pipeline from vk_pipeline_get has (dynamicStates in vk_pipeline.c: keep them in step), set for a fullscreen pass with no depth. */
void vk_state_set_fullscreen(VkCommandBuffer in_cmd, uint32_t in_width, uint32_t in_height) {
    VkViewport viewport = {0};
    VkRect2D   scissor = {0};

    viewport.width         = (float)in_width;
    viewport.height        = (float)in_height;
    viewport.maxDepth      = 1.0f;
    scissor.extent.width   = in_width;
    scissor.extent.height  = in_height;

    vkCmdSetViewport(in_cmd, 0, 1, &viewport);
    vkCmdSetScissor(in_cmd, 0, 1, &scissor);
    vkCmdSetLineWidth(in_cmd, 1.0f);
    vkCmdSetDepthBias(in_cmd, 0.0f, 0.0f, 0.0f);
    vkCmdSetCullMode(in_cmd, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(in_cmd, VK_FRONT_FACE_CLOCKWISE);
    vkCmdSetDepthTestEnable(in_cmd, VK_FALSE);
    vkCmdSetDepthWriteEnable(in_cmd, VK_FALSE);
    vkCmdSetDepthCompareOp(in_cmd, VK_COMPARE_OP_ALWAYS);
    vkCmdSetDepthBiasEnable(in_cmd, VK_FALSE);
}
