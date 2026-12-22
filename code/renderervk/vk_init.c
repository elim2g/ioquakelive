/*
 * vk_init.c -- renderer-level Vulkan lifetime: what InitOpenGL, GLimp_Init
 * and the GL swap did for renderergl2.
 *
 * The window, device and swapchain are created on the first R_Init and kept
 * across map changes (RE_Shutdown(qfalse)), like the GL context was.
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_imp.h"
#include "vk_program.h"

static cvar_t* r_framesInFlight;

// renderergl2's code reads these to choose GL paths; the modern desktop ones are what this back end emulates
int qglMajorVersion   = 4;
int qglMinorVersion   = 5;
int qglesMajorVersion = 0;
int qglesMinorVersion = 0;

void vk_state_init(void);
void vk_state_shutdown(void);



/* The renderergl2 capability flags, as this back end provides them. */
void VK_FillRefConfig(void) {
    Com_Memset(&glRefConfig, 0, sizeof(glRefConfig));

    glRefConfig.glslMajorVersion     = 4;
    glRefConfig.glslMinorVersion     = 50;
    glRefConfig.glslMaxAnimatedBones = IQM_MAX_JOINTS;
    glRefConfig.framebufferObject    = qtrue;
    glRefConfig.maxRenderbufferSize  = vk.deviceProperties.limits.maxFramebufferWidth;
    glRefConfig.maxColorAttachments  = VK_MAX_COLOR_ATTACHMENTS;
    glRefConfig.textureFloat         = qtrue;
    glRefConfig.textureCompression   = TCR_NONE;
    glRefConfig.swizzleNormalmap     = qfalse;
    glRefConfig.framebufferBlit      = qtrue;
    glRefConfig.seamlessCubeMap      = qtrue;
    glRefConfig.vertexArrayObject    = qtrue;
    glRefConfig.directStateAccess    = qtrue;
    glRefConfig.maxVertexAttribs     = ATTR_INDEX_COUNT;
    glRefConfig.gpuVertexAnimation   = qtrue;
    glRefConfig.vaoCacheGlIndexType  = GL_UNSIGNED_SHORT;
    glRefConfig.vaoCacheGlIndexSize  = sizeof(glIndex_t);
}



/*
 * InitOpenGL's job: the window, device and back-end state on first use;
 * afterwards (map changes) only the per-init state.
 */
void VK_InitRenderer(void) {
    int width, height;

    r_framesInFlight = ri.Cvar_Get("r_framesInFlight", "2", CVAR_ARCHIVE);
    ri.Cvar_CheckRange(r_framesInFlight, 1, VK_MAX_FRAMES_IN_FLIGHT, qtrue);
    ri.Cvar_SetDescription(r_framesInFlight, "Frames the CPU may queue ahead of the GPU. 1 is lowest latency, higher smooths uneven frame times. Takes effect immediately.");

    if (!vk.device) {
        VKimp_Init();

        VKimp_GetDrawableSize(&width, &height);
        vk_create_swapchain(width, height, r_swapInterval->integer != 0);
        r_swapInterval->modified = qfalse;
        vk_create_frames(r_framesInFlight->integer);
        r_framesInFlight->modified = qfalse;

        vk_upload_init();
        vk_buffer_init();
        vk_image_init();
        vk_pipeline_init();
        vk_state_init();
        vk_stats_init();
        vk_shader_check_constants();

        glConfig.textureEnvAddAvailable = qtrue;
        glConfig.maxTextureSize         = vk.deviceProperties.limits.maxImageDimension2D;
        glConfig.numTextureUnits        = 16;
    }

    VK_FillRefConfig();
}



void VK_ShutdownRenderer(qboolean destroyWindow) {
    if (!vk.device || !destroyWindow) {
        return;
    }

    vk_wait_idle();
    vk_run_deletions(qtrue);

    vk_state_shutdown();
    vk_pipeline_shutdown();
    vk_shader_shutdown();
    vk_image_shutdown();
    vk_buffer_shutdown();
    vk_upload_shutdown();
    vk_destroy_frames();
    vk_destroy_swapchain();
    vk_destroy_device();
    vk_destroy_instance();
    VKimp_Shutdown();
    vk_unload_library();

    Com_Memset(&vk, 0, sizeof(vk));
}



/*
 * Front-end frame start: applies r_framesInFlight changes and recreates a
 * stale swapchain, both of which need the GPU idle and no frame recording.
 * Returns qfalse when there is no window area to draw to.
 */
qboolean VK_BeginFrame(void) {
    int width, height;

    if (vk.recording) {
        return qtrue;
    }

    if (r_framesInFlight->modified) {
        vk_wait_idle();
        vk_destroy_frames();
        vk_create_frames(r_framesInFlight->integer);
        r_framesInFlight->modified = qfalse;
    }

    // Quake Live applies r_swapInterval without a vid_restart
    if (r_swapInterval->modified) {
        vk.swapchainStale         = qtrue;
        vk.suboptimalAccepted     = qfalse;
        r_swapInterval->modified  = qfalse;
    }

    // a resize the driver didn't report as out of date
    VKimp_GetDrawableSize(&width, &height);
    if (vk.swapchain && width > 0 && height > 0 && (width != vk.swapchainDrawableWidth || height != vk.swapchainDrawableHeight)) {
        vk.swapchainStale     = qtrue;
        vk.suboptimalAccepted = qfalse;
    }

    // a minimised window has no area: keep the stale swapchain until it has one again
    if (vk.swapchainStale) {
        VKimp_GetDrawableSize(&width, &height);
        if (width > 0 && height > 0) {
            vk_wait_idle();
            vk_create_swapchain(width, height, r_swapInterval->integer != 0);
        }
    }

    return vk.swapchain != VK_NULL_HANDLE;
}



/* RB_SwapBuffers: present what tr.renderFbo holds, then window housekeeping. */
void VK_EndFrame(void) {
    vk_stats_mark(VK_STATS_BACKEND_DONE);

    if (tr.renderFbo && tr.renderFbo->colorImage[0]) {
        int finalProgram = 0;

        // colour correction: gamma and contrast here instead of the hardware ramp (R_ColorCorrectActive)
        if (R_ColorCorrectActive() && tr.colorCorrectShader.program) {
            vec4_t cc;

            cc[0] = r_gamma->value > 0.0f ? 1.0f / r_gamma->value : 1.0f;
            cc[1] = 1.0f;  // overbright is applied while shading, as in renderergl2
            cc[2] = r_contrast->value;
            cc[3] = 0.0f;
            GLSL_SetUniformVec4(&tr.colorCorrectShader, UNIFORM_COLORCORRECT, cc);
            finalProgram = tr.colorCorrectShader.program;
        }
        vk_frame_present(tr.renderFbo->colorImage[0]->texnum, finalProgram);
    } else {
        vk_frame_discard();
    }

    VKimp_EndFrame();
    vk_stats_mark(VK_STATS_FRAME_DONE);
}



void VK_DiscardFrame(void) {
    vk_frame_discard();
}



void GLimp_LogComment(char* comment) {
    (void)comment;
}



void GLimp_Minimize(void) {
    VKimp_Minimize();
}



/* gfxmeminfo: what the device holds, for spotting leaks across map changes. */
void VK_PrintMemInfo(void) {
    VmaTotalStatistics stats;
    int                images = 0, buffers = 0, programs = 0, i;

    if (!vk.device) {
        return;
    }

    for (i = 1; i < VK_MAX_IMAGES; i++) {
        images += vk_images[i].inUse;
    }
    for (i = 1; i < VK_MAX_BUFFERS; i++) {
        buffers += vk_buffers[i].inUse;
    }
    for (i = 1; i < VK_MAX_PROGRAMS; i++) {
        programs += vk_programs[i].inUse;
    }

    vmaCalculateStatistics(vk.allocator, &stats);
    ri.Printf(PRINT_ALL, "Vulkan memory: %.1f MB in %u allocations (%.1f MB used by %u resources)\n", stats.total.statistics.blockBytes / (1024.0 * 1024.0), stats.total.statistics.blockCount, stats.total.statistics.allocationBytes / (1024.0 * 1024.0), stats.total.statistics.allocationCount);
    ri.Printf(PRINT_ALL, "Vulkan objects: %d images, %d buffers, %d programs, %d pipelines\n", images, buffers, programs, vk_pipeline_count());
}
