/*
 * vk_state.h -- the GL layer the forked renderergl2 code calls, implemented
 * on Vulkan.
 *
 * Written in the renderer's own types (image_t, FBO_t, vao_t,
 * shaderProgram_t) so tr_*.c never see Vulkan headers. Included at the end of
 * tr_local.h.
 */

#ifndef VK_STATE_H
#define VK_STATE_H

// --- Init and lifetime (vk_init.c) ---
void     VK_InitRenderer(void);         // window, device, swapchain, frames, back-end state
void     VK_ShutdownRenderer(qboolean destroyWindow);
void     VK_FillRefConfig(void);        // glRefConfig values that describe this back end
qboolean VK_BeginFrame(void);           // per-frame cvar changes; qfalse while there is no swapchain to present to
void     VK_EndFrame(void);             // present tr.renderFbo
void     VK_PrintMemInfo(void);         // gfxmeminfo
qboolean vk_probe(void);                // a usable device exists; called before the window
void     VK_DiscardFrame(void);         // a Com_Error left the frame unfinished
void     VKimp_RestoreGamma(void);      // the display's gamma ramp back to how the window found it

// --- r_vkStats (vk_stats.c): the points a frame passes, in order, and what is counted ---
typedef enum {
    VK_STATS_BEGIN_FRAME,   // RE_BeginFrame
    VK_STATS_END_FRAME,     // RE_EndFrame
    VK_STATS_BACKEND_DONE,  // the back end reached the swap
    VK_STATS_PRESENTED,     // submitted and presented
    VK_STATS_FRAME_DONE,    // the throttle wait is over
    VK_STATS_POINTS
} vkStatsPoint_t;

typedef enum {
    VK_STATS_DRAWS,
    VK_STATS_PIPELINE_BINDS,
    VK_STATS_DESCRIPTOR_PUSHES,
    VK_STATS_COUNTERS
} vkStatsCounter_t;

void vk_stats_init(void);
void vk_stats_mark(vkStatsPoint_t in_point);
void vk_stats_count(vkStatsCounter_t in_counter);

// --- Images (vk_image.c) ---
#define VK_IMAGE_CUBE          0x01
#define VK_IMAGE_COLOR_TARGET  0x02
#define VK_IMAGE_DEPTH_TARGET  0x04
#define VK_IMAGE_COVERAGE      0x08  // single channel read as (1,1,1,R): the font atlas
#define VK_IMAGE_STENCIL       0x10

int  vk_image_create(int in_width, int in_height, int in_mips, int in_internalFormat, int in_vkFlags);
void vk_image_destroy(int in_slot);
void vk_image_alloc(image_t* io_image, int in_width, int in_height, int in_mips, int in_internalFormat, int in_vkFlags);
void vk_image_upload(image_t* in_image, int in_face, int in_mip, int in_x, int in_y, int in_width, int in_height, int in_dataFormat, int in_dataType, int in_rowLength, const void* in_data);
void vk_image_upload_compressed(image_t* in_image, int in_face, int in_mip, int in_x, int in_y, int in_width, int in_height, const void* in_data, int in_size);
void vk_image_free(image_t* io_image);

// --- Buffers (vk_buffer.c) ---
void vk_vao_create(vao_t* io_vao, const void* in_vertexes, int in_vertexesSize, const void* in_indexes, int in_indexesSize, qboolean in_dynamic);
void vk_vao_free(vao_t* io_vao);

// --- State (vk_state.c) ---
void vk_fbo_attachments_changed(FBO_t* in_fbo);
void vk_bind_fbo(FBO_t* in_fbo);
void vk_viewport(int in_x, int in_y, int in_width, int in_height);
void vk_scissor(int in_x, int in_y, int in_width, int in_height);
void vk_depth_range(float in_near, float in_far);
void vk_clear_color(float in_r, float in_g, float in_b, float in_a);
void vk_clear(int in_glBits);
void vk_color_mask(qboolean in_r, qboolean in_g, qboolean in_b, qboolean in_a);
void vk_gl_enable(int in_cap, qboolean in_enable);
void vk_gl_depth_func(int in_func);
void vk_gl_depth_mask(qboolean in_mask);
void vk_gl_blend_func(int in_src, int in_dst);
void vk_gl_cull_face(int in_face);
void vk_gl_polygon_mode(int in_mode);
void vk_gl_polygon_offset(float in_factor, float in_units);
FBO_t* vk_current_fbo(void);
void vk_bind_texture(int in_tmu, image_t* in_image);
void vk_unbind_textures(void);
void vk_bind_vao(vao_t* in_vao);
void vk_upload_tess(uint32_t in_attribBits);
void vk_upload_vao_data(vao_t* in_vao, const void* in_vertexes, int in_vertexesSize, const void* in_indexes, int in_indexesSize);
void vk_vertex_attrib_offset(int in_attribIndex, int in_extraOffset);
void vk_bind_program(shaderProgram_t* in_program);
void vk_draw_elements(int in_numIndexes, int in_firstIndex, int in_baseVertex);
void vk_read_pixels(FBO_t* in_fbo, int in_x, int in_y, int in_width, int in_height, int in_glFormat, byte* out_pixels);
void vk_blit_fbo(FBO_t* in_src, const int in_srcBox[4], FBO_t* in_dst, const int in_dstBox[4], int in_glBuffers, int in_glFilter);

// --- Programs (vk_shader.c) ---
void     vk_shader_check_coverage(void);  // after GLSL_InitGPUShaders: warns if build_shaders.py and tr_glsl.c disagree
qboolean vk_program_create(shaderProgram_t* io_program, const char* in_name, const char* in_defines, int in_attribs);
void     vk_program_free(shaderProgram_t* io_program);
qboolean vk_program_bind_uniform(shaderProgram_t* io_program, int in_uniformNum, const char* in_name);
void     vk_program_set_uniform(shaderProgram_t* io_program, int in_uniformNum, const void* in_data, int in_elemBytes, int in_count);

#endif  // VK_STATE_H
