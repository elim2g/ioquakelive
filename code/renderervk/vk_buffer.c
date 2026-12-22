/*
 * vk_buffer.c -- buffers: device-local static geometry, and the per-frame
 * ring that holds everything written while a frame is recorded (dynamic
 * vertices, indexes, uniform blocks).
 *
 * A frame slot's ring is reset once that slot's fence shows the GPU is done
 * with it. A ring that overflows takes an extra chunk for the rest of the
 * frame and is enlarged the next time the slot is used, so nothing stalls.
 */

#include "tr_local.h"
#include "vk_local.h"

#define VK_RING_INITIAL_SIZE (8 * 1024 * 1024)
#define VK_RING_MAX_CHUNKS   16

typedef struct {
    VkBuffer      buffer;
    VmaAllocation allocation;
    byte*         mapped;
    VkDeviceSize  size;
    VkDeviceSize  used;
} vkRingChunk_t;

typedef struct {
    vkRingChunk_t chunks[VK_RING_MAX_CHUNKS];
    int           numChunks;
    VkDeviceSize  highWater;  // bytes used in the slot's last frame
} vkRing_t;

vkBuffer_t vk_buffers[VK_MAX_BUFFERS];

static vkRing_t s_rings[VK_MAX_FRAMES_IN_FLIGHT];
static int      s_ringSlot = -1;  // the slot whose ring takes allocations now



static void vk_ring_add_chunk(vkRing_t* io_ring, VkDeviceSize in_size) {
    VkBufferCreateInfo      bufferInfo = {0};
    VmaAllocationCreateInfo allocInfo = {0};
    VmaAllocationInfo       info;
    vkRingChunk_t*          chunk;

    if (io_ring->numChunks == VK_RING_MAX_CHUNKS) {
        ri.Error(ERR_DROP, "Vulkan: frame data ring overflow");
    }

    chunk = &io_ring->chunks[io_ring->numChunks++];

    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size  = in_size;
    bufferInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

    // device-local and host-visible where the platform offers it (ReBAR, UMA)
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    allocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;  // writes are never flushed

    VK_CHECK(vmaCreateBuffer(vk.allocator, &bufferInfo, &allocInfo, &chunk->buffer, &chunk->allocation, &info));
    chunk->mapped = info.pMappedData;
    chunk->size   = in_size;
    chunk->used   = 0;
}



static void vk_ring_free(vkRing_t* io_ring) {
    int i;

    for (i = 0; i < io_ring->numChunks; i++) {
        vmaDestroyBuffer(vk.allocator, io_ring->chunks[i].buffer, io_ring->chunks[i].allocation);
    }

    Com_Memset(io_ring, 0, sizeof(*io_ring));
}



void vk_buffer_init(void) {
    Com_Memset(vk_buffers, 0, sizeof(vk_buffers));
    Com_Memset(s_rings, 0, sizeof(s_rings));
    s_ringSlot = -1;

    vk_buffers[0].inUse = qtrue;  // 0 means "no buffer"
}



/* The device must be idle. */
void vk_buffer_shutdown(void) {
    int i;

    for (i = 1; i < VK_MAX_BUFFERS; i++) {
        vk_buffer_release(i);
    }

    for (i = 0; i < VK_MAX_FRAMES_IN_FLIGHT; i++) {
        vk_ring_free(&s_rings[i]);
    }

    s_ringSlot = -1;
}



/*
 * Called when a frame slot starts recording, after its fence was waited: the
 * GPU is done with everything the slot's ring held. A ring that needed extra
 * chunks last time is replaced by one chunk big enough for all of it.
 */
void vk_ring_begin_frame(int in_slot) {
    vkRing_t* ring = &s_rings[in_slot];
    int       i;

    if (ring->numChunks > 1) {
        VkDeviceSize size = ring->chunks[0].size;

        while (size < ring->highWater * 5 / 4) {
            size *= 2;
        }

        vk_ring_free(ring);
        vk_ring_add_chunk(ring, size);
    } else if (ring->numChunks == 0) {
        vk_ring_add_chunk(ring, VK_RING_INITIAL_SIZE);
    }

    ring->highWater = 0;
    for (i = 0; i < ring->numChunks; i++) {
        ring->chunks[i].used = 0;
    }

    s_ringSlot = in_slot;
}



/* Space in the recording frame's ring; valid until that frame retires. */
void* vk_ring_alloc(VkDeviceSize in_size, VkDeviceSize in_align, VkBuffer* out_buffer, VkDeviceSize* out_offset) {
    vkRing_t*      ring;
    vkRingChunk_t* chunk;
    VkDeviceSize   offset;

    vk_frame_cmd();  // makes sure a slot is recording and its ring was reset

    ring  = &s_rings[s_ringSlot];
    chunk = &ring->chunks[ring->numChunks - 1];

    if (in_align < 4) {
        in_align = 4;
    }

    offset = (chunk->used + in_align - 1) & ~(in_align - 1);
    if (offset + in_size > chunk->size) {
        vk_ring_add_chunk(ring, MAX(chunk->size, in_size));
        chunk  = &ring->chunks[ring->numChunks - 1];
        offset = 0;
    }

    ring->highWater += (offset - chunk->used) + in_size;  // padding plus the allocation
    chunk->used      = offset + in_size;
    *out_buffer      = chunk->buffer;
    *out_offset      = offset;

    return chunk->mapped + offset;
}



static void vk_buffer_fill_static(int in_slot, VkDeviceSize in_offset, const void* in_data, VkDeviceSize in_size);

/* A device-local buffer filled through the upload batch. */
int vk_buffer_create_static(const void* in_data, VkDeviceSize in_size, VkBufferUsageFlags in_usage) {
    VkBufferCreateInfo      bufferInfo = {0};
    VmaAllocationCreateInfo allocInfo = {0};
    vkBuffer_t*             buffer = NULL;
    int                     i;

    for (i = 1; i < VK_MAX_BUFFERS; i++) {
        if (!vk_buffers[i].inUse) {
            buffer = &vk_buffers[i];
            break;
        }
    }

    if (!buffer) {
        ri.Error(ERR_DROP, "Vulkan: out of buffer slots (%d)", VK_MAX_BUFFERS);
    }

    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size  = MAX(in_size, 4);
    bufferInfo.usage = in_usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VK_CHECK(vmaCreateBuffer(vk.allocator, &bufferInfo, &allocInfo, &buffer->buffer, &buffer->allocation, NULL));
    buffer->inUse = qtrue;
    buffer->size  = bufferInfo.size;

    if (in_data && in_size > 0) {
        vk_buffer_fill_static(i, 0, in_data, in_size);
    }

    return i;
}



/*
 * Fills a static buffer through the upload batch. Only for a buffer no
 * submitted work uses yet: nothing orders the copy after earlier reads, so
 * changing data a frame may still read means a new buffer (VAO data that
 * changes per frame goes through the ring instead).
 */
static void vk_buffer_fill_static(int in_slot, VkDeviceSize in_offset, const void* in_data, VkDeviceSize in_size) {
    VkBufferCopy region = {0};
    VkBuffer     staging;
    VkDeviceSize stagingOffset;
    void*        dst;

    if (in_slot <= 0 || in_size == 0) {
        return;
    }

    dst = vk_upload_stage(in_size, 16, &staging, &stagingOffset);
    Com_Memcpy(dst, in_data, in_size);

    region.srcOffset = stagingOffset;
    region.dstOffset = in_offset;
    region.size      = in_size;
    vkCmdCopyBuffer(vk_upload_cmd(), staging, vk_buffers[in_slot].buffer, 1, &region);
}



/* Immediate release; callers go through the deferred-deletion queue. */
void vk_buffer_release(int in_slot) {
    vkBuffer_t* buffer;

    if (in_slot <= 0 || in_slot >= VK_MAX_BUFFERS) {
        return;
    }

    buffer = &vk_buffers[in_slot];
    if (buffer->inUse && buffer->buffer) {
        vmaDestroyBuffer(vk.allocator, buffer->buffer, buffer->allocation);
    }

    Com_Memset(buffer, 0, sizeof(*buffer));
}



/*
 * Static VAOs get device-local vertex and index buffers. Dynamic ones (the
 * tess VAO) get none: their data goes into the frame ring at each draw.
 */
void vk_vao_create(vao_t* io_vao, const void* in_vertexes, int in_vertexesSize, const void* in_indexes, int in_indexesSize, qboolean in_dynamic) {
    io_vao->vertexesVBO = 0;
    io_vao->indexesIBO  = 0;

    if (in_dynamic) {
        return;
    }

    io_vao->vertexesVBO = vk_buffer_create_static(in_vertexes, in_vertexesSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    if (in_indexesSize > 0) {
        io_vao->indexesIBO = vk_buffer_create_static(in_indexes, in_indexesSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    }
}



void vk_vao_free(vao_t* io_vao) {
    if (io_vao->vertexesVBO) {
        vk_defer_delete(VK_DELETE_BUFFER_SLOT, io_vao->vertexesVBO);
    }
    if (io_vao->indexesIBO) {
        vk_defer_delete(VK_DELETE_BUFFER_SLOT, io_vao->indexesIBO);
    }

    io_vao->vertexesVBO = 0;
    io_vao->indexesIBO  = 0;
}
