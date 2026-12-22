/*
 * vk_frame.c -- frames in flight: lazy command buffer begin, late swapchain
 * acquire, submit and present, and deferred destruction.
 *
 * A slot starts recording at the first back-end command of a frame. At the
 * end of the frame its rendering is submitted first; the swapchain image is
 * acquired only after that, so the GPU has work while acquire blocks, and a
 * second, small submit draws the frame into it through the final
 * colour-correction pass (or copies it, with colour correction off). The
 * CPU then waits for the next slot to retire before returning, so the wait
 * happens before the next frame's input is read rather than in the middle of
 * drawing it.
 * Everything destroyed while frames may still use it waits in a queue tagged
 * with the frame number.
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_program.h"

#define VK_INITIAL_DELETIONS 8192

typedef struct {
    vkDeleteType_t type;
    uint64_t       handle;
    uint64_t       frame;  // free once this frame has retired
} vkDeletion_t;

static vkDeletion_t* s_deletions;  // grows: what the frame being recorded may use can't be freed early
static int           s_maxDeletions;
static int           s_numDeletions;
static qboolean     s_renderingSubmitted;  // the frame's rendering buffer is closed (between the two submits)



void vk_create_frames(int in_count) {
    int i;

    vk.framesInFlight = in_count;
    vk.frameIndex     = 0;

    for (i = 0; i < in_count; i++) {
        vkFrame_t*                  frame = &vk.frames[i];
        VkCommandPoolCreateInfo     poolInfo = {0};
        VkCommandBufferAllocateInfo allocInfo = {0};
        VkFenceCreateInfo           fenceInfo = {0};
        VkSemaphoreCreateInfo       semInfo = {0};

        poolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = vk.queueFamily;
        VK_CHECK(vkCreateCommandPool(vk.device, &poolInfo, NULL, &frame->commandPool));

        allocInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool        = frame->commandPool;
        allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(vk.device, &allocInfo, &frame->commandBuffer));
        VK_CHECK(vkAllocateCommandBuffers(vk.device, &allocInfo, &frame->presentBuffer));

        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(vk.device, &fenceInfo, NULL, &frame->inFlight));

        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VK_CHECK(vkCreateSemaphore(vk.device, &semInfo, NULL, &frame->imageAcquired));

        frame->frameNumber = 0;
    }

    ri.Printf(PRINT_ALL, "Vulkan: %d frames in flight\n", in_count);
}



/* The device must be idle and no frame recording. */
void vk_destroy_frames(void) {
    int i;

    for (i = 0; i < vk.framesInFlight; i++) {
        vkFrame_t* frame = &vk.frames[i];

        vkDestroySemaphore(vk.device, frame->imageAcquired, NULL);
        vkDestroyFence(vk.device, frame->inFlight, NULL);
        vkDestroyCommandPool(vk.device, frame->commandPool, NULL);
        Com_Memset(frame, 0, sizeof(*frame));
    }

    vk.framesInFlight = 0;
    vk.frameIndex     = 0;
}



/* Waits until the slot's previous frame has retired, then frees what it held. */
static void vk_frame_wait_slot(vkFrame_t* io_frame) {
    VK_CHECK(vkWaitForFences(vk.device, 1, &io_frame->inFlight, VK_TRUE, UINT64_MAX));
    if (io_frame->frameNumber > vk.completedFrame) {
        vk.completedFrame = io_frame->frameNumber;
    }
    vk_run_deletions(qfalse);
}



/* The open command buffer of the frame being recorded; starts the frame if needed. */
VkCommandBuffer vk_frame_cmd(void) {
    vkFrame_t*               frame = &vk.frames[vk.frameIndex];
    VkCommandBufferBeginInfo beginInfo = {0};

    if (vk.recording) {
        return frame->commandBuffer;
    }

    vk_frame_wait_slot(frame);  // normally already done at the end of the last frame

    VK_CHECK(vkResetCommandPool(vk.device, frame->commandPool, 0));
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(frame->commandBuffer, &beginInfo));

    vk.frameNumber++;
    vk.recording = qtrue;

    vk_ring_begin_frame(vk.frameIndex);
    vk_state_frame_begun();

    return frame->commandBuffer;
}



/* Ends the frame's rendering and submits it after the pending upload batch. */
static void vk_frame_submit_rendering(void) {
    vkFrame_t*                frame = &vk.frames[vk.frameIndex];
    VkCommandBufferSubmitInfo cmdInfo = {0};
    VkSubmitInfo2             submit = {0};

    s_renderingSubmitted = qtrue;  // set first: after any failure from here the buffer must not be ended again
    VK_CHECK(vkEndCommandBuffer(frame->commandBuffer));

    vk_upload_submit();

    cmdInfo.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = frame->commandBuffer;

    submit.sType                  = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos    = &cmdInfo;

    VK_CHECK(vkResetFences(vk.device, 1, &frame->inFlight));
    VK_CHECK(vkQueueSubmit2(vk.queue, 1, &submit, VK_NULL_HANDLE));
}



/*
 * The frame's last submit: the present copy when an image was acquired,
 * else nothing. Its fence covers everything submitted before it. Moves on
 * to the next slot.
 */
static void vk_frame_finish(qboolean in_withImage) {
    vkFrame_t*                frame = &vk.frames[vk.frameIndex];
    VkCommandBufferSubmitInfo cmdInfo = {0};
    VkSemaphoreSubmitInfo     waitInfo = {0};
    VkSemaphoreSubmitInfo     signalInfo = {0};
    VkSubmitInfo2             submit = {0};

    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;

    if (in_withImage) {
        cmdInfo.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cmdInfo.commandBuffer = frame->presentBuffer;

        // the image is written by a blit or by the final draw
        waitInfo.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitInfo.semaphore = frame->imageAcquired;
        waitInfo.stageMask = VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

        signalInfo.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signalInfo.semaphore = vk.renderFinished[vk.imageIndex];
        signalInfo.stageMask = VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

        submit.commandBufferInfoCount   = 1;
        submit.pCommandBufferInfos      = &cmdInfo;
        submit.waitSemaphoreInfoCount   = 1;
        submit.pWaitSemaphoreInfos      = &waitInfo;
        submit.signalSemaphoreInfoCount = 1;
        submit.pSignalSemaphoreInfos    = &signalInfo;
    }

    // an error between the two submits (shutdown discard) can leave the fence unreset
    if (vkGetFenceStatus(vk.device, frame->inFlight) == VK_SUCCESS) {
        VK_CHECK(vkResetFences(vk.device, 1, &frame->inFlight));
    }
    VK_CHECK(vkQueueSubmit2(vk.queue, 1, &submit, frame->inFlight));
    s_renderingSubmitted = qfalse;

    frame->frameNumber = vk.frameNumber;
    vk.recording       = qfalse;
    vk.frameIndex      = (vk.frameIndex + 1) % vk.framesInFlight;
}



/* Copies the source to the swapchain image, flipped vertically (render targets are stored bottom row first, as in GL). */
static void vk_frame_blit_to_swapchain(VkCommandBuffer in_cmd, int in_sourceImageSlot) {
    vkImage_t*  src = &vk_images[in_sourceImageSlot];
    VkImage     dst = vk.swapchainImages[vk.imageIndex];
    VkImageBlit blit = {0};
    qboolean    sameSize = src->width == vk.swapchainExtent.width && src->height == vk.swapchainExtent.height;

    vk_image_transition(in_cmd, in_sourceImageSlot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk_image_barrier(in_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, 0, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.srcOffsets[1].x           = src->width;
    blit.srcOffsets[1].y           = src->height;
    blit.srcOffsets[1].z           = 1;
    blit.dstSubresource            = blit.srcSubresource;
    blit.dstOffsets[0].y           = vk.swapchainExtent.height;  // flip: row 0 of the source is the bottom of the screen
    blit.dstOffsets[1].x           = vk.swapchainExtent.width;
    blit.dstOffsets[1].z           = 1;
    vkCmdBlitImage(in_cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, sameSize ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

    // dst stage is in the renderFinished signal stages, so the transition is ordered before present
    vk_image_barrier(in_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT, 0);
    vk_image_transition(in_cmd, in_sourceImageSlot, vk_image_resting_layout(src));
}



/* What the final pass needs, resolved before the swapchain image is acquired: each can raise an error. */
typedef struct {
    VkPipeline             pipeline;
    VkDescriptorBufferInfo block;     // range 0: the program has no uniform block
    VkSampler              sampler;
} vkFinalPass_t;

static void vk_frame_prepare_final_pass(int in_sourceImageSlot, int in_program, vkFinalPass_t* out_pass) {
    vkProgram_t*    program = &vk_programs[in_program];
    vkImage_t*      src = &vk_images[in_sourceImageSlot];
    vkPipelineKey_t key;
    qboolean        sameSize = src->width == vk.swapchainExtent.width && src->height == vk.swapchainExtent.height;

    Com_Memset(out_pass, 0, sizeof(*out_pass));
    Com_Memset(&key, 0, sizeof(key));
    key.program         = in_program;
    key.colorMask       = 0xF;
    key.numColorFormats = 1;
    key.colorFormats[0] = vk.swapchainFormat;
    out_pass->pipeline  = vk_pipeline_get(&key);

    if (program->blockSize) {
        void* block = vk_ring_alloc(program->blockSize, vk.deviceProperties.limits.minUniformBufferOffsetAlignment, &out_pass->block.buffer, &out_pass->block.offset);

        Com_Memcpy(block, program->block, program->blockSize);
        out_pass->block.range = program->blockSize;
    }

    // texel for texel when the sizes match, else scaled
    out_pass->sampler = sameSize ? vk_image_sampler(GL_NEAREST, GL_NEAREST, qtrue, 1.0f, 0.0f) : vk_image_sampler(GL_LINEAR, GL_LINEAR, qtrue, 1.0f, 0.0f);
}



/*
 * Draws the final program (colour correction) over the whole swapchain image,
 * sampling the source: a fullscreen triangle that flips and scales as it
 * samples, and writes alpha 1.
 */
static void vk_frame_draw_to_swapchain(VkCommandBuffer in_cmd, int in_sourceImageSlot, int in_program, const vkFinalPass_t* in_pass) {
    vkProgram_t*              program = &vk_programs[in_program];
    vkImage_t*                src = &vk_images[in_sourceImageSlot];
    VkImage                   dst = vk.swapchainImages[vk.imageIndex];
    VkRenderingAttachmentInfo color = {0};
    VkRenderingInfo           rendering = {0};
    VkWriteDescriptorSet      writes[2];
    VkDescriptorImageInfo     imageInfo = {0};
    uint32_t                  numWrites = 0;

    vk_image_transition(in_cmd, in_sourceImageSlot, vk_image_resting_layout(src));
    vk_image_barrier(in_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    color.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView   = vk.swapchainViews[vk.imageIndex];
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp      = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pixel is written
    color.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;

    rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent    = vk.swapchainExtent;
    rendering.layerCount           = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments    = &color;
    vkCmdBeginRendering(in_cmd, &rendering);

    vkCmdBindPipeline(in_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, in_pass->pipeline);
    vk_state_set_fullscreen(in_cmd, vk.swapchainExtent.width, vk.swapchainExtent.height);

    Com_Memset(writes, 0, sizeof(writes));
    if (in_pass->block.range) {
        writes[numWrites].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[numWrites].dstBinding      = program->blockBinding;
        writes[numWrites].descriptorCount = 1;
        writes[numWrites].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[numWrites].pBufferInfo     = &in_pass->block;
        numWrites++;
    }
    if (program->numSamplers) {
        imageInfo.sampler     = in_pass->sampler;
        imageInfo.imageView   = src->view;
        imageInfo.imageLayout = vk_image_resting_layout(src);

        writes[numWrites].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[numWrites].dstBinding      = program->samplers[0].binding;
        writes[numWrites].descriptorCount = 1;
        writes[numWrites].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[numWrites].pImageInfo      = &imageInfo;
        numWrites++;
    }
    if (numWrites) {
        vkCmdPushDescriptorSetKHR(in_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, program->layout, 0, numWrites, writes);
    }

    vkCmdDraw(in_cmd, 3, 1, 0, 0);
    vkCmdEndRendering(in_cmd);

    // dst stage is in the renderFinished signal stages, so the transition is ordered before present
    vk_image_barrier(in_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
}



/*
 * Puts the source image on a freshly acquired swapchain image, through the
 * final program when one is given (colour correction), else by a blit, and
 * presents it. Returns qfalse when there was no image to present to; the
 * recorded work is submitted either way, so tracked image layouts stay true.
 */
qboolean vk_frame_present(int in_sourceImageSlot, int in_finalProgram) {
    VkCommandBuffer          cmd;
    VkCommandBufferBeginInfo beginInfo = {0};
    VkResult                 result;
    qboolean                 acquired = qfalse;
    vkFinalPass_t            finalPass = {0};

    vk_frame_cmd();
    vk_state_end_scope();
    vk_frame_submit_rendering();

    // anything that can fail goes before the acquire, which must be followed by a present
    if (in_finalProgram && vk.swapchain && !vk.swapchainStale) {
        vk_frame_prepare_final_pass(in_sourceImageSlot, in_finalProgram, &finalPass);
    }

    if (vk.swapchain && !vk.swapchainStale) {
        result = vkAcquireNextImageKHR(vk.device, vk.swapchain, UINT64_MAX, vk.frames[vk.frameIndex].imageAcquired, VK_NULL_HANDLE, &vk.imageIndex);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
            acquired = qtrue;
            // recreate once; a surface that stays suboptimal keeps the new swapchain
            if (result == VK_SUBOPTIMAL_KHR && !vk.suboptimalAccepted) {
                vk.swapchainStale     = qtrue;
                vk.suboptimalAccepted = qtrue;
            }
        } else if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            vk.swapchainStale     = qtrue;
            vk.suboptimalAccepted = qfalse;
        } else {
            ri.Error(ERR_FATAL, "vkAcquireNextImageKHR failed: %s", vk_result_string(result));
        }
    }

    if (acquired) {
        cmd             = vk.frames[vk.frameIndex].presentBuffer;
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));

        if (in_finalProgram) {
            vk_frame_draw_to_swapchain(cmd, in_sourceImageSlot, in_finalProgram, &finalPass);
        } else {
            vk_frame_blit_to_swapchain(cmd, in_sourceImageSlot);
        }

        VK_CHECK(vkEndCommandBuffer(cmd));
    }

    vk_frame_finish(acquired);

    if (acquired) {
        VkPresentInfoKHR present = {0};
        uint32_t         imageIndex = vk.imageIndex;

        present.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores    = &vk.renderFinished[imageIndex];
        present.swapchainCount     = 1;
        present.pSwapchains        = &vk.swapchain;
        present.pImageIndices      = &imageIndex;

        result = vkQueuePresentKHR(vk.queue, &present);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            vk.swapchainStale     = qtrue;
            vk.suboptimalAccepted = qfalse;
        } else if (result == VK_SUBOPTIMAL_KHR && !vk.suboptimalAccepted) {
            vk.swapchainStale     = qtrue;
            vk.suboptimalAccepted = qtrue;
        } else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            ri.Error(ERR_FATAL, "vkQueuePresentKHR failed: %s", vk_result_string(result));
        }
    }

    // throttle here, before the next frame's input is read; r_finish waits for this very frame
    vk_stats_mark(VK_STATS_PRESENTED);
    vk_frame_wait_slot(&vk.frames[vk.frameIndex]);
    if (r_finish->integer) {
        vk_frame_wait_slot(&vk.frames[(vk.frameIndex + vk.framesInFlight - 1) % vk.framesInFlight]);
    }

    return acquired;
}



/*
 * Finishes a frame a Com_Error longjmp left half-recorded. It is submitted
 * without presenting: nothing it references can have been destroyed yet
 * (destruction waits for the frame to retire), and dropping it would leave
 * the tracked image layouts describing commands that never ran.
 */
void vk_frame_discard(void) {
    if (!vk.recording) {
        return;
    }

    if (!s_renderingSubmitted) {
        vk_state_end_scope();
        vk_frame_submit_rendering();
    }
    vk_frame_finish(qfalse);
}



/* Everything submitted so far has finished; pending deletions run. */
void vk_wait_idle(void) {
    if (!vk.device) {
        return;
    }

    vk_upload_submit();
    VK_CHECK(vkDeviceWaitIdle(vk.device));

    vk.completedFrame = vk.recording ? vk.frameNumber - 1 : vk.frameNumber;
    vk_run_deletions(qfalse);
}



/*
 * Queues a resource for destruction once no frame can still use it: the
 * frame being recorded, or the next one if none is (the open upload batch is
 * submitted with it).
 */
void vk_defer_delete(vkDeleteType_t in_type, uint64_t in_handle) {
    vkDeletion_t* deletion;

    if (s_numDeletions == s_maxDeletions) {
        int           grown = s_maxDeletions ? s_maxDeletions * 2 : VK_INITIAL_DELETIONS;
        vkDeletion_t* bigger = ri.Malloc(grown * sizeof(*bigger));

        if (s_deletions) {
            Com_Memcpy(bigger, s_deletions, s_numDeletions * sizeof(*bigger));
            ri.Free(s_deletions);
        }
        s_deletions    = bigger;
        s_maxDeletions = grown;
    }

    deletion         = &s_deletions[s_numDeletions++];
    deletion->type   = in_type;
    deletion->handle = in_handle;
    deletion->frame  = vk.recording ? vk.frameNumber : vk.frameNumber + 1;
}



/* Destroys everything whose frame has retired, or everything if in_all (device idle). */
void vk_run_deletions(qboolean in_all) {
    int i, kept = 0;

    for (i = 0; i < s_numDeletions; i++) {
        vkDeletion_t* deletion = &s_deletions[i];

        if (!in_all && deletion->frame > vk.completedFrame) {
            s_deletions[kept++] = *deletion;
            continue;
        }

        switch (deletion->type) {
            case VK_DELETE_IMAGE_SLOT:
                vk_image_release_slot((int)deletion->handle);
                break;
            case VK_DELETE_BUFFER_SLOT:
                vk_buffer_release((int)deletion->handle);
                break;
        }
    }

    s_numDeletions = kept;

    // the device is going away (vk_run_deletions(qtrue) at shutdown)
    if (in_all && s_deletions) {
        ri.Free(s_deletions);
        s_deletions    = NULL;
        s_maxDeletions = 0;
    }
}
