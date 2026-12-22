/*
 * vk_upload.c -- upload batches: copies from staging memory into images and
 * buffers, recorded into their own command buffer.
 *
 * A batch is submitted ahead of the next frame (or earlier when its staging
 * fills), so everything it writes is ready before any later draw. Staging
 * memory is recycled once the batch's fence signals.
 */

#include "vk_local.h"

#define VK_STAGING_BLOCK_SIZE (16 * 1024 * 1024)
#define VK_MAX_STAGING_BLOCKS 64
#define VK_MAX_BATCHES        8
#define VK_MAX_BATCH_IMAGES   1024
#define VK_BATCH_FLUSH_BYTES  (64 * 1024 * 1024)

typedef struct {
    VkBuffer      buffer;
    VmaAllocation allocation;
    byte*         mapped;
    VkDeviceSize  size;
    VkDeviceSize  used;
} vkStagingBlock_t;

typedef struct {
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;
    qboolean         inFlight;
    int              blocks[VK_MAX_STAGING_BLOCKS];  // indexes into s_blocks
    int              numBlocks;
    VkDeviceSize     stagedBytes;
    int              images[VK_MAX_BATCH_IMAGES];
    int              numImages;
} vkBatch_t;

static vkStagingBlock_t s_blocks[VK_MAX_STAGING_BLOCKS];
static int              s_numBlocks;
static qboolean         s_blockFree[VK_MAX_STAGING_BLOCKS];

static vkBatch_t s_batches[VK_MAX_BATCHES];
static vkBatch_t* s_open;  // the batch recording now, if any

static byte s_imageTouched[VK_MAX_IMAGES];  // touched by the open batch



void vk_upload_init(void) {
    int i;

    Com_Memset(s_blocks, 0, sizeof(s_blocks));
    Com_Memset(s_batches, 0, sizeof(s_batches));
    Com_Memset(s_imageTouched, 0, sizeof(s_imageTouched));
    s_numBlocks = 0;
    s_open      = NULL;

    for (i = 0; i < VK_MAX_BATCHES; i++) {
        VkCommandPoolCreateInfo     poolInfo = {0};
        VkCommandBufferAllocateInfo allocInfo = {0};
        VkFenceCreateInfo           fenceInfo = {0};

        poolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = vk.queueFamily;
        VK_CHECK(vkCreateCommandPool(vk.device, &poolInfo, NULL, &s_batches[i].pool));

        allocInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool        = s_batches[i].pool;
        allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(vk.device, &allocInfo, &s_batches[i].cmd));

        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(vk.device, &fenceInfo, NULL, &s_batches[i].fence));
    }
}



/* The device must be idle. A batch still open is thrown away. */
void vk_upload_shutdown(void) {
    int i;

    for (i = 0; i < VK_MAX_BATCHES; i++) {
        vkDestroyFence(vk.device, s_batches[i].fence, NULL);
        vkDestroyCommandPool(vk.device, s_batches[i].pool, NULL);
    }

    for (i = 0; i < s_numBlocks; i++) {
        vmaDestroyBuffer(vk.allocator, s_blocks[i].buffer, s_blocks[i].allocation);
    }

    Com_Memset(s_blocks, 0, sizeof(s_blocks));
    Com_Memset(s_batches, 0, sizeof(s_batches));
    s_numBlocks = 0;
    s_open      = NULL;
}



/* Returns a batch's staging blocks once its fence shows the GPU is done with them. */
static void vk_upload_retire(vkBatch_t* io_batch) {
    int i;

    if (!io_batch->inFlight || vkGetFenceStatus(vk.device, io_batch->fence) != VK_SUCCESS) {
        return;
    }

    for (i = 0; i < io_batch->numBlocks; i++) {
        s_blocks[io_batch->blocks[i]].used = 0;
        s_blockFree[io_batch->blocks[i]]   = qtrue;
    }

    io_batch->numBlocks   = 0;
    io_batch->stagedBytes = 0;
    io_batch->inFlight    = qfalse;
}



static vkBatch_t* vk_upload_open(void) {
    VkCommandBufferBeginInfo beginInfo = {0};
    vkBatch_t*               batch = NULL;
    int                      i;

    if (s_open) {
        return s_open;
    }

    for (i = 0; i < VK_MAX_BATCHES && !batch; i++) {
        vk_upload_retire(&s_batches[i]);
        if (!s_batches[i].inFlight) {
            batch = &s_batches[i];
        }
    }

    if (!batch) {
        // every batch is still on the GPU: wait for the oldest-looking one
        VK_CHECK(vkWaitForFences(vk.device, 1, &s_batches[0].fence, VK_TRUE, UINT64_MAX));
        vk_upload_retire(&s_batches[0]);
        batch = &s_batches[0];
    }

    VK_CHECK(vkResetCommandPool(vk.device, batch->pool, 0));
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(batch->cmd, &beginInfo));

    // No global barrier: a buffer is only filled before first use (vk_buffer_fill_static),
    // and an image re-upload is ordered after earlier reads by its layout transition.

    batch->numImages = 0;
    s_open           = batch;

    return batch;
}



VkCommandBuffer vk_upload_cmd(void) {
    return vk_upload_open()->cmd;
}



static int vk_upload_get_block(VkDeviceSize in_minSize) {
    VkBufferCreateInfo      bufferInfo = {0};
    VmaAllocationCreateInfo allocInfo = {0};
    VmaAllocationInfo       info;
    vkStagingBlock_t*       block;
    int                     i;

    for (i = 0; i < s_numBlocks; i++) {
        if (s_blockFree[i] && s_blocks[i].size >= in_minSize) {
            s_blockFree[i] = qfalse;
            return i;
        }
    }

    if (s_numBlocks == VK_MAX_STAGING_BLOCKS) {
        return -1;
    }

    block = &s_blocks[s_numBlocks];

    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size  = MAX(in_minSize, VK_STAGING_BLOCK_SIZE);
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    allocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;  // writes are never flushed

    VK_CHECK(vmaCreateBuffer(vk.allocator, &bufferInfo, &allocInfo, &block->buffer, &block->allocation, &info));
    block->mapped = info.pMappedData;
    block->size   = bufferInfo.size;
    block->used   = 0;

    s_blockFree[s_numBlocks] = qfalse;

    return s_numBlocks++;
}



/*
 * Reserves staging memory in the open batch. The pointer is valid until the
 * batch is submitted; copy commands must read from the returned buffer and
 * offset. Large or many uploads flush the batch first so staging stays bounded.
 */
void* vk_upload_stage(VkDeviceSize in_size, VkDeviceSize in_align, VkBuffer* out_buffer, VkDeviceSize* out_offset) {
    vkBatch_t*        batch;
    vkStagingBlock_t* block = NULL;
    VkDeviceSize      offset = 0;
    int               slot;

    if (in_align < 16) {
        in_align = 16;
    }

    batch = vk_upload_open();
    if (batch->stagedBytes + in_size > VK_BATCH_FLUSH_BYTES && batch->stagedBytes > 0) {
        vk_upload_submit();
        batch = vk_upload_open();
    }

    if (batch->numBlocks > 0) {
        block  = &s_blocks[batch->blocks[batch->numBlocks - 1]];
        offset = (block->used + in_align - 1) & ~(in_align - 1);
        if (offset + in_size > block->size) {
            block = NULL;
        }
    }

    if (!block) {
        if (batch->numBlocks == VK_MAX_STAGING_BLOCKS) {
            vk_upload_submit();
            batch = vk_upload_open();
        }

        slot = vk_upload_get_block(in_size);
        if (slot < 0) {
            // all blocks are owned by batches on the GPU; drain them and try again
            vk_upload_submit();
            vk_wait_idle();
            batch = vk_upload_open();
            slot  = vk_upload_get_block(in_size);
            if (slot < 0) {
                ri.Error(ERR_FATAL, "Vulkan: out of upload staging memory");
            }
        }

        batch->blocks[batch->numBlocks++] = slot;
        block  = &s_blocks[slot];
        offset = 0;
    }

    block->used        = offset + in_size;
    batch->stagedBytes += in_size;
    *out_buffer        = block->buffer;
    *out_offset        = offset;

    return block->mapped + offset;
}



/*
 * Puts an image into TRANSFER_DST for the open batch, once per batch. The
 * batch returns it to its resting layout when it is submitted.
 */
void vk_upload_touch_image(int in_slot) {
    vkBatch_t* batch = vk_upload_open();

    // another copy into the same image this batch: order it after the earlier ones
    if (s_imageTouched[in_slot]) {
        vkImage_t* image = &vk_images[in_slot];

        vk_image_barrier(batch->cmd, image->image, image->aspect, image->mipLevels, image->layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        return;
    }

    if (batch->numImages == VK_MAX_BATCH_IMAGES) {
        vk_upload_submit();
        batch = vk_upload_open();
    }

    vk_image_transition(batch->cmd, in_slot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    s_imageTouched[in_slot]           = 1;
    batch->images[batch->numImages++] = in_slot;
}



/* Ends and submits the open batch, if there is one. */
void vk_upload_submit(void) {
    VkCommandBufferSubmitInfo cmdInfo = {0};
    VkSubmitInfo2             submit = {0};
    vkBatch_t*                batch = s_open;
    int                       i;

    if (!batch) {
        return;
    }

    for (i = 0; i < batch->numImages; i++) {
        int slot = batch->images[i];

        vk_image_transition(batch->cmd, slot, vk_image_resting_layout(&vk_images[slot]));
        s_imageTouched[slot] = 0;
    }

    // buffer contents are read as vertices, indexes and uniforms from here on
    vk_memory_barrier(batch->cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT);

    VK_CHECK(vkEndCommandBuffer(batch->cmd));
    VK_CHECK(vkResetFences(vk.device, 1, &batch->fence));

    cmdInfo.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdInfo.commandBuffer = batch->cmd;

    submit.sType                  = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos    = &cmdInfo;
    VK_CHECK(vkQueueSubmit2(vk.queue, 1, &submit, batch->fence));

    batch->inFlight = qtrue;
    s_open          = NULL;
}
