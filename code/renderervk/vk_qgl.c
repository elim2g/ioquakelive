/*
 * vk_qgl.c -- the GL entry points renderergl2's code calls for plain state,
 * clears and readbacks, implemented on Vulkan.
 *
 * qgl.h declares every qgl* as a function pointer; renderervk defines the
 * ones below and nothing else. Any other GL call is an unresolved symbol at
 * link time, so nothing GL reaches Vulkan unnoticed.
 */

#include "tr_local.h"
#include "vk_local.h"



static void APIENTRY vkgl_Viewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    vk_viewport(x, y, width, height);
}

static void APIENTRY vkgl_Scissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    vk_scissor(x, y, width, height);
}

static void APIENTRY vkgl_DepthRange(GLclampd near_val, GLclampd far_val) {
    vk_depth_range((float)near_val, (float)far_val);
}

static void APIENTRY vkgl_ClearColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {
    vk_clear_color(red, green, blue, alpha);
}

static void APIENTRY vkgl_Clear(GLbitfield mask) {
    vk_clear(mask);
}

/* renderergl2 only clears depth to 1 and stencil to 0, which vk_clear always uses. */
static void APIENTRY vkgl_ClearDepth(GLclampd depth) {
    (void)depth;
}

static void APIENTRY vkgl_ClearStencil(GLint s) {
    (void)s;
}

static void APIENTRY vkgl_ColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha) {
    vk_color_mask(red, green, blue, alpha);
}

static void APIENTRY vkgl_Enable(GLenum cap) {
    vk_gl_enable(cap, qtrue);
}

static void APIENTRY vkgl_Disable(GLenum cap) {
    vk_gl_enable(cap, qfalse);
}

static void APIENTRY vkgl_DepthFunc(GLenum func) {
    vk_gl_depth_func(func);
}

static void APIENTRY vkgl_DepthMask(GLboolean flag) {
    vk_gl_depth_mask(flag);
}

static void APIENTRY vkgl_BlendFunc(GLenum sfactor, GLenum dfactor) {
    vk_gl_blend_func(sfactor, dfactor);
}

static void APIENTRY vkgl_CullFace(GLenum mode) {
    vk_gl_cull_face(mode);
}

static void APIENTRY vkgl_PolygonMode(GLenum face, GLenum mode) {
    (void)face;
    vk_gl_polygon_mode(mode);
}

static void APIENTRY vkgl_PolygonOffset(GLfloat factor, GLfloat units) {
    vk_gl_polygon_offset(factor, units);
}

static void APIENTRY vkgl_LineWidth(GLfloat width) {
    (void)width;  // lines are 1 pixel wide; only debug views draw them
}

/* Rendering happens on the GPU's schedule; there is nothing to wait for here. */
static void APIENTRY vkgl_Finish(void) {
}

/* Draws always go to the bound FBO; the window is only written at present. */
static void APIENTRY vkgl_DrawBuffer(GLenum mode) {
    (void)mode;
}

static GLenum APIENTRY vkgl_GetError(void) {
    return GL_NO_ERROR;
}

/* Stencil passes (r_measureOverdraw, stencil shadows) aren't supported. */
static void APIENTRY vkgl_StencilFunc(GLenum func, GLint ref, GLuint mask) {
    (void)func;
    (void)ref;
    (void)mask;
}

static void APIENTRY vkgl_StencilMask(GLuint mask) {
    (void)mask;
}

static void APIENTRY vkgl_StencilOp(GLenum fail, GLenum zfail, GLenum zpass) {
    (void)fail;
    (void)zfail;
    (void)zpass;
}

static void APIENTRY vkgl_GetIntegerv(GLenum pname, GLint* params) {
    switch (pname) {
        case GL_PACK_ALIGNMENT:
        case GL_UNPACK_ALIGNMENT:
            *params = 1;  // vk_read_pixels and the uploads use tightly packed rows
            break;
        case GL_MAX_TEXTURE_SIZE:
            *params = (GLint)vk.deviceProperties.limits.maxImageDimension2D;
            break;
        default:
            ri.Printf(PRINT_DEVELOPER, "Vulkan: glGetIntegerv(0x%x) isn't emulated\n", pname);
            *params = 0;
            break;
    }
}

/* Bottom row first, as GL returns it; waits for the GPU. */
static void APIENTRY vkgl_ReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid* pixels) {
    if (format == GL_STENCIL_INDEX) {
        Com_Memset(pixels, 0, (size_t)width * height);
        return;
    }

    if ((format == GL_DEPTH_COMPONENT && type != GL_FLOAT) || (format != GL_DEPTH_COMPONENT && type != GL_UNSIGNED_BYTE)) {
        ri.Error(ERR_DROP, "Vulkan: glReadPixels with format 0x%x type 0x%x isn't emulated", format, type);
    }

    vk_read_pixels(vk_current_fbo(), x, y, width, height, format, pixels);
}

/* glCopyTexSubImage2D from the current render target: its depth for a depth texture, else its first colour attachment. */
static void APIENTRY vkgl_CopyTextureSubImage2DEXT(GLuint texture, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height) {
    FBO_t*          fbo = vk_current_fbo();
    vkImage_t*      dst = &vk_images[texture];
    qboolean        depth = (dst->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    int             srcSlot;
    int             face = (target == GL_TEXTURE_2D) ? 0 : (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X);
    VkImageCopy     region = {0};
    VkCommandBuffer cmd;

    srcSlot = depth ? vk_fbo_depth_slot(fbo) : vk_fbo_color_slot(fbo, 0);

    if (!texture || !srcSlot || srcSlot == (int)texture) {
        return;
    }

    vk_state_end_scope();
    cmd = vk_frame_cmd();

    vk_image_transition(cmd, srcSlot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk_image_transition(cmd, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    region.srcSubresource.aspectMask     = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount     = 1;
    region.dstSubresource.aspectMask     = region.srcSubresource.aspectMask;
    region.dstSubresource.mipLevel       = level;
    region.dstSubresource.baseArrayLayer = face;
    region.dstSubresource.layerCount     = 1;
    region.srcOffset.x                   = x;
    region.srcOffset.y                   = y;
    region.dstOffset.x                   = xoffset;
    region.dstOffset.y                   = yoffset;
    region.extent.width                  = width;
    region.extent.height                 = height;
    region.extent.depth                  = 1;
    vkCmdCopyImage(cmd, vk_images[srcSlot].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_image_transition(cmd, srcSlot, vk_image_resting_layout(&vk_images[srcSlot]));
    vk_image_transition(cmd, texture, vk_image_resting_layout(dst));
}

/* renderergl2 asks for GPU mipmaps only on cubemaps it has just rendered. */
static void APIENTRY vkgl_GenerateTextureMipmapEXT(GLuint texture, GLenum target) {
    (void)target;

    if (texture) {
        vk_state_end_scope();
        vk_image_generate_mips(vk_frame_cmd(), texture);
    }
}

/* Occlusion queries: glRefConfig.occlusionQuery is off, so these are never reached. */
static void APIENTRY vkgl_GenQueries(GLsizei n, GLuint* ids) {
    Com_Memset(ids, 0, n * sizeof(*ids));
}

static void APIENTRY vkgl_DeleteQueries(GLsizei n, const GLuint* ids) {
    (void)n;
    (void)ids;
}

static void APIENTRY vkgl_BeginQuery(GLenum target, GLuint id) {
    (void)target;
    (void)id;
}

static void APIENTRY vkgl_EndQuery(GLenum target) {
    (void)target;
}

static void APIENTRY vkgl_GetQueryObjectuiv(GLuint id, GLenum pname, GLuint* params) {
    (void)id;
    (void)pname;
    *params = 0;
}

/* Unbinding by name 0 (GL_SetDefaultState); VAOs are bound through R_BindVao. */
static void APIENTRY vkgl_BindBuffer(GLenum target, GLuint buffer) {
    (void)target;
    (void)buffer;
}

static void APIENTRY vkgl_BindVertexArray(GLuint array) {
    (void)array;
}

static const GLubyte* APIENTRY vkgl_GetString(GLenum name) {
    switch (name) {
        case GL_VENDOR:   return (const GLubyte*)glConfig.vendor_string;
        case GL_RENDERER: return (const GLubyte*)glConfig.renderer_string;
        case GL_VERSION:  return (const GLubyte*)glConfig.version_string;
        default:          return (const GLubyte*)"";
    }
}

static const GLubyte* APIENTRY vkgl_GetStringi(GLenum name, GLuint index) {
    (void)name;
    (void)index;
    return (const GLubyte*)"";
}



Viewportproc*                 qglViewport                 = vkgl_Viewport;
Scissorproc*                  qglScissor                  = vkgl_Scissor;
DepthRangeproc*               qglDepthRange               = vkgl_DepthRange;
ClearColorproc*               qglClearColor               = vkgl_ClearColor;
Clearproc*                    qglClear                    = vkgl_Clear;
ClearDepthproc*               qglClearDepth               = vkgl_ClearDepth;
ClearStencilproc*             qglClearStencil             = vkgl_ClearStencil;
ColorMaskproc*                qglColorMask                = vkgl_ColorMask;
Enableproc*                   qglEnable                   = vkgl_Enable;
Disableproc*                  qglDisable                  = vkgl_Disable;
DepthFuncproc*                qglDepthFunc                = vkgl_DepthFunc;
DepthMaskproc*                qglDepthMask                = vkgl_DepthMask;
BlendFuncproc*                qglBlendFunc                = vkgl_BlendFunc;
CullFaceproc*                 qglCullFace                 = vkgl_CullFace;
PolygonModeproc*              qglPolygonMode              = vkgl_PolygonMode;
PolygonOffsetproc*            qglPolygonOffset            = vkgl_PolygonOffset;
LineWidthproc*                qglLineWidth                = vkgl_LineWidth;
Finishproc*                   qglFinish                   = vkgl_Finish;
DrawBufferproc*               qglDrawBuffer               = vkgl_DrawBuffer;
GetErrorproc*                 qglGetError                 = vkgl_GetError;
StencilFuncproc*              qglStencilFunc              = vkgl_StencilFunc;
StencilMaskproc*              qglStencilMask              = vkgl_StencilMask;
StencilOpproc*                qglStencilOp                = vkgl_StencilOp;
GetIntegervproc*              qglGetIntegerv              = vkgl_GetIntegerv;
ReadPixelsproc*               qglReadPixels               = vkgl_ReadPixels;
CopyTextureSubImage2DEXTproc* qglCopyTextureSubImage2DEXT = vkgl_CopyTextureSubImage2DEXT;
GenerateTextureMipmapEXTproc* qglGenerateTextureMipmapEXT = vkgl_GenerateTextureMipmapEXT;
GenQueriesproc*               qglGenQueries               = vkgl_GenQueries;
DeleteQueriesproc*            qglDeleteQueries            = vkgl_DeleteQueries;
BeginQueryproc*               qglBeginQuery               = vkgl_BeginQuery;
EndQueryproc*                 qglEndQuery                 = vkgl_EndQuery;
GetQueryObjectuivproc*        qglGetQueryObjectuiv        = vkgl_GetQueryObjectuiv;
BindBufferproc*               qglBindBuffer               = vkgl_BindBuffer;
BindVertexArrayproc*          qglBindVertexArray          = vkgl_BindVertexArray;
GetStringproc*                qglGetString                = vkgl_GetString;
GetStringiproc*               qglGetStringi               = vkgl_GetStringi;

void(APIENTRYP qglLockArraysEXT)(GLint first, GLsizei count) = NULL;
void(APIENTRYP qglUnlockArraysEXT)(void)                     = NULL;
