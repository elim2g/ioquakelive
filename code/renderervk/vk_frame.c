/*
 * vk_frame.c -- frames in flight: per-slot command buffers and sync, image
 * acquire, submit and present.
 *
 * A slot is reused only after its fence shows the GPU finished with it, so
 * up to framesInFlight frames are queued ahead of the display.
 */

#include "vk_local.h"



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

        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(vk.device, &fenceInfo, NULL, &frame->inFlight));

        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VK_CHECK(vkCreateSemaphore(vk.device, &semInfo, NULL, &frame->imageAcquired));
    }

    ri.Printf(PRINT_ALL, "Vulkan: %d frames in flight\n", in_count);
}



/* The device must be idle. */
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



static void vk_image_barrier(VkCommandBuffer in_cmd, VkImage in_image, VkImageLayout in_oldLayout, VkImageLayout in_newLayout, VkPipelineStageFlags2 in_srcStage, VkAccessFlags2 in_srcAccess, VkPipelineStageFlags2 in_dstStage, VkAccessFlags2 in_dstAccess) {
    VkImageMemoryBarrier2 barrier = {0};
    VkDependencyInfo      dep = {0};

    barrier.sType                       = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.srcStageMask                = in_srcStage;
    barrier.srcAccessMask               = in_srcAccess;
    barrier.dstStageMask                = in_dstStage;
    barrier.dstAccessMask               = in_dstAccess;
    barrier.oldLayout                   = in_oldLayout;
    barrier.newLayout                   = in_newLayout;
    barrier.srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
    barrier.image                       = in_image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;

    dep.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers    = &barrier;

    vkCmdPipelineBarrier2(in_cmd, &dep);
}



/* Resets the slot's commands and starts recording a cleared colour attachment into the acquired image. */
static void vk_record_frame_start(vkFrame_t* in_frame, const float in_clearColor[4]) {
    VkCommandBufferBeginInfo  beginInfo = {0};
    VkRenderingAttachmentInfo color = {0};
    VkRenderingInfo           rendering = {0};

    VK_CHECK(vkResetCommandPool(vk.device, in_frame->commandPool, 0));

    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(in_frame->commandBuffer, &beginInfo));

    vk_image_barrier(in_frame->commandBuffer, vk.swapchainImages[vk.imageIndex], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    color.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView   = vk.swapchainViews[vk.imageIndex];
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp      = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
    Com_Memcpy(color.clearValue.color.float32, in_clearColor, sizeof(float) * 4);

    rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent    = vk.swapchainExtent;
    rendering.layerCount           = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments    = &color;
    vkCmdBeginRendering(in_frame->commandBuffer, &rendering);
}



/*
 * Waits for this slot's previous frame, acquires a swapchain image and
 * starts recording into it with a clear. Leaves vk.frameStarted false when
 * there is nothing to draw to (minimised, or the swapchain went stale);
 * the caller recreates the swapchain and tries again next frame.
 */
void vk_begin_frame(const float in_clearColor[4]) {
    vkFrame_t* frame;
    VkResult   result;

    vk_discard_frame();

    if (!vk.swapchain || vk.swapchainStale) {
        return;
    }

    frame = &vk.frames[vk.frameIndex];
    VK_CHECK(vkWaitForFences(vk.device, 1, &frame->inFlight, VK_TRUE, UINT64_MAX));

    result = vkAcquireNextImageKHR(vk.device, vk.swapchain, UINT64_MAX, frame->imageAcquired, VK_NULL_HANDLE, &vk.imageIndex);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        vk.swapchainStale = qtrue;
        return;
    }
    if (result == VK_SUBOPTIMAL_KHR) {
        // the image is acquired and its semaphore will signal, so draw this one
        vk.swapchainStale = qtrue;
    } else if (result != VK_SUCCESS) {
        ri.Error(ERR_FATAL, "vkAcquireNextImageKHR failed: %s", vk_result_string(result));
    }

    vk_record_frame_start(frame, in_clearColor);
    vk.frameStarted = qtrue;
}



/*
 * Finishes a frame that was started but never ended, such as one a
 * Com_Error longjmp left. What it recorded may reference resources the
 * error path frees, so it is thrown away; the acquired image is presented
 * cleared to black, which hands it back to the swapchain.
 */
void vk_discard_frame(void) {
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    if (!vk.frameStarted) {
        return;
    }

    vk.frameStarted = qfalse;  // a failure below must not lead back here
    vk_record_frame_start(&vk.frames[vk.frameIndex], black);
    vk.frameStarted = qtrue;
    vk_end_frame();
}



void vk_end_frame(void) {
    vkFrame_t*                frame;
    VkCommandBufferSubmitInfo cmdInfo = {0};
    VkSemaphoreSubmitInfo     waitInfo = {0};
    VkSemaphoreSubmitInfo     signalInfo = {0};
    VkSubmitInfo2             submit = {0};
    VkPresentInfoKHR          present = {0};
    VkResult                  result;

    if (!vk.frameStarted) {
        return;
    }

    frame = &vk.frames[vk.frameIndex];

    vkCmdEndRendering(frame->commandBuffer);
    // dst stage matches the renderFinished signal stage, so the layout transition is ordered before present
    vk_image_barrier(frame->commandBuffer, vk.swapchainImages[vk.imageIndex], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
    VK_CHECK(vkEndCommandBuffer(frame->commandBuffer));

    cmdInfo.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = frame->commandBuffer;

    waitInfo.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    waitInfo.semaphore = frame->imageAcquired;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    signalInfo.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signalInfo.semaphore = vk.renderFinished[vk.imageIndex];
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    // reset only now: a frame abandoned before this point must leave the fence signalled
    VK_CHECK(vkResetFences(vk.device, 1, &frame->inFlight));

    submit.sType                    = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount   = 1;
    submit.pWaitSemaphoreInfos      = &waitInfo;
    submit.commandBufferInfoCount   = 1;
    submit.pCommandBufferInfos      = &cmdInfo;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos    = &signalInfo;
    VK_CHECK(vkQueueSubmit2(vk.queue, 1, &submit, frame->inFlight));

    present.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores    = &vk.renderFinished[vk.imageIndex];
    present.swapchainCount     = 1;
    present.pSwapchains        = &vk.swapchain;
    present.pImageIndices      = &vk.imageIndex;

    result = vkQueuePresentKHR(vk.queue, &present);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        vk.swapchainStale = qtrue;
    } else if (result != VK_SUCCESS) {
        ri.Error(ERR_FATAL, "vkQueuePresentKHR failed: %s", vk_result_string(result));
    }

    vk.frameIndex   = (vk.frameIndex + 1) % vk.framesInFlight;
    vk.frameStarted = qfalse;
}
