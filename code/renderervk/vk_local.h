/*
 * vk_local.h -- Vulkan internals shared by the vk_*.c files.
 *
 * The forked front end never includes this; it reaches Vulkan only through
 * vk_state.h, which is written in the renderer's own types.
 */

#ifndef VK_LOCAL_H
#define VK_LOCAL_H

#include "../qcommon/q_shared.h"
#include "../renderercommon/tr_public.h"

#include "volk.h"

#define VMA_STATIC_VULKAN_FUNCTIONS  0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include "vk_mem_alloc.h"

/*
 * Integer types.
 * uint32_t: a plain count, size or index read from Vulkan or SPIR-V, any copy
 * of one, a count built up to fill a Vulkan structure, Vulkan enum values
 * kept in fixed-width fields (the pipeline key and the state that fills it),
 * bit masks, and counters allowed to wrap. vk_spirv.c works in SPIR-V's
 * words throughout.
 * int: everything else: the front end's counts and sizes, GL enums and
 * bitfields (GLenum appears only in vk_qgl.c's GL signatures), image, buffer
 * and program slots (the front end keeps them in unsigned fields such as
 * texnum and vertexesVBO), #define and enum bounds, and the renderer's own
 * bookkeeping, with -1 for a missing index. Vulkan's signed offsets are
 * int32_t, the same type.
 * Vulkan's own types (VkDeviceSize, Vk*Flags, enums), frame numbers
 * (uint64_t) and other libraries' types (size_t, long, SDL's) keep theirs.
 *
 * A loop index takes the type of its bound. Conversions between 32-bit types
 * are implicit, except a comparison or the two sides of ?: mixing
 * signedness, which are cast (an int constant needs none; -Wsign-compare
 * enforces this). MIN and MAX take their wider operand's type, so ARRAY_LEN
 * (a size_t) next to a 32-bit count is cast to the count's type. A wider
 * value (size_t, ptrdiff_t, long, uint64_t) narrowed to 32 bits is cast to
 * the type it goes into, unless it is a constant. A byte count or offset
 * that could pass INT_MAX is computed in size_t (VkDeviceSize for a Vulkan
 * one) by widening its first operand; a product with sizeof already is. A
 * printf argument is cast to its format's type when they differ, and an enum
 * always is: its underlying type is the compiler's choice.
 */
#define VK_ARRAY_LEN(x) ((int)ARRAY_LEN(x))  // ARRAY_LEN (a size_t) for an int index or count

#define VK_MAX_FRAMES_IN_FLIGHT   3
#define VK_MAX_TMUS               16
#define VK_MAX_SWAPCHAIN_IMAGES   8
#define VK_MAX_IMAGES             4096
#define VK_MAX_BUFFERS            8192

typedef struct {
    VkCommandPool   commandPool;
    VkCommandBuffer commandBuffer;  // the frame's rendering
    VkCommandBuffer presentBuffer;  // the copy to the swapchain image, submitted after acquire
    VkFence         inFlight;       // signalled when this slot's last submit retires
    VkSemaphore     imageAcquired;  // signalled by vkAcquireNextImageKHR
    uint64_t        frameNumber;    // the frame last submitted from this slot
} vkFrame_t;

typedef struct {
    // --- Instance and device ---
    VkInstance                 instance;
    VkDebugUtilsMessengerEXT   debugMessenger;
    VkSurfaceKHR               surface;
    VkPhysicalDevice           physicalDevice;
    VkPhysicalDeviceProperties deviceProperties;
    VkDevice                   device;
    uint32_t                   queueFamily;  // graphics + present
    VkQueue                    queue;
    VmaAllocator               allocator;

    // --- Optional device features we turned on ---
    qboolean fillModeNonSolid;
    qboolean imageViewSwizzle;   // false only on portability devices without it (MoltenVK)
    qboolean samplerAnisotropy;
    float    maxAnisotropy;

    // --- Swapchain ---
    VkSwapchainKHR   swapchain;
    VkFormat         swapchainFormat;
    VkExtent2D       swapchainExtent;
    VkPresentModeKHR presentMode;
    uint32_t         swapchainImageCount;
    VkImage          swapchainImages[VK_MAX_SWAPCHAIN_IMAGES];
    VkImageView      swapchainViews[VK_MAX_SWAPCHAIN_IMAGES];
    VkSemaphore      renderFinished[VK_MAX_SWAPCHAIN_IMAGES];  // per image: present has no fence to tell us when it's free
    qboolean         swapchainStale;                           // recreate before the next acquire
    int              swapchainDrawableWidth, swapchainDrawableHeight;  // the window size it was made for
    qboolean         suboptimalAccepted;  // recreated once for VK_SUBOPTIMAL_KHR; kept until out of date, resized or vsync changes

    // --- Frames in flight ---
    vkFrame_t frames[VK_MAX_FRAMES_IN_FLIGHT];
    int       framesInFlight;
    int       frameIndex;
    uint32_t  imageIndex;
    qboolean  recording;       // the current slot's command buffer is open
    uint64_t  frameNumber;     // the frame being recorded; frames are numbered from 1
    uint64_t  completedFrame;  // every frame up to this one has retired on the GPU
} vkState_t;

extern vkState_t vk;
extern refimport_t ri;

// --- Images (vk_image.c) ---
typedef struct {
    qboolean              inUse;
    VkImage               image;
    VmaAllocation         allocation;
    VkImageView           view;            // every mip and layer; a cube view for cubemaps
    VkImageView           faceViews[6];    // single-face 2D views of a cube render target
    VkFormat              format;
    VkImageAspectFlags    aspect;
    VkImageUsageFlags     usage;
    uint32_t              width, height, mipLevels, layers;
    qboolean              cube;
    qboolean              linearFilter;    // the format can be sampled with linear filtering
    qboolean              expandCoverage;  // R8 coverage stored as RGBA8 (1,1,1,R): no view swizzle
    VkImageLayout         layout;          // layout after every command recorded so far
} vkImage_t;

extern vkImage_t vk_images[VK_MAX_IMAGES];

int           vk_pipeline_count(void);
void          vk_state_set_fullscreen(VkCommandBuffer in_cmd, uint32_t in_width, uint32_t in_height);
qboolean      vk_frame_present(int in_sourceImageSlot, int in_finalProgram);  // in_finalProgram 0: plain blit
void          vk_state_textures_changed(void);
struct FBO_s;
int           vk_fbo_color_slot(const struct FBO_s* in_fbo, int in_index);  // image slot of an attachment, or 0
int           vk_fbo_depth_slot(const struct FBO_s* in_fbo);
void          vk_image_init(void);
void          vk_image_shutdown(void);
int           vk_image_alloc_slot(void);
void          vk_image_create_slot(int in_slot, uint32_t in_width, uint32_t in_height, uint32_t in_mips, uint32_t in_layers, qboolean in_cube, VkFormat in_format, VkImageUsageFlags in_usage, const VkComponentMapping* in_swizzle);
void          vk_image_release_slot(int in_slot);
void          vk_image_transition(VkCommandBuffer in_cmd, int in_slot, VkImageLayout in_newLayout);
VkImageLayout vk_image_resting_layout(const vkImage_t* in_image);
void          vk_image_generate_mips(VkCommandBuffer in_cmd, int in_slot);
VkSampler     vk_image_sampler(int in_minFilter, int in_magFilter, qboolean in_clamp, float in_anisotropy, float in_maxLod);

// --- Upload batches (vk_upload.c) ---
void            vk_upload_init(void);
void            vk_upload_shutdown(void);
VkCommandBuffer vk_upload_cmd(void);
void*           vk_upload_stage(VkDeviceSize in_size, VkDeviceSize in_align, VkBuffer* out_buffer, VkDeviceSize* out_offset);
void            vk_upload_touch_image(int in_slot);
void            vk_upload_submit(void);

// --- Buffers and rings (vk_buffer.c) ---
typedef struct {
    qboolean      inUse;
    VkBuffer      buffer;
    VmaAllocation allocation;
    VkDeviceSize  size;
    void*         mapped;  // host-visible buffers only
} vkBuffer_t;

extern vkBuffer_t vk_buffers[VK_MAX_BUFFERS];

void  vk_buffer_init(void);
void  vk_buffer_shutdown(void);
int   vk_buffer_create_static(const void* in_data, VkDeviceSize in_size, VkBufferUsageFlags in_usage);
void  vk_buffer_release(int in_slot);
void* vk_ring_alloc(VkDeviceSize in_size, VkDeviceSize in_align, VkBuffer* out_buffer, VkDeviceSize* out_offset);
void  vk_ring_begin_frame(int in_slot);

// --- Deferred destruction (vk_frame.c) ---
typedef enum {
    VK_DELETE_IMAGE_SLOT,
    VK_DELETE_BUFFER_SLOT
} vkDeleteType_t;

void vk_defer_delete(vkDeleteType_t in_type, int in_slot);
void vk_run_deletions(qboolean in_all);

// --- Frames (vk_frame.c) ---
void            vk_create_frames(int in_count);
void            vk_destroy_frames(void);
VkCommandBuffer vk_frame_cmd(void);
void            vk_frame_discard(void);
void            vk_wait_idle(void);

// --- State (vk_state.c) ---
void vk_state_end_scope(void);
void vk_state_frame_begun(void);

// --- vk_instance.c ---
qboolean    vk_probe(void);
void        vk_unload_library(void);
const char* vk_library_path(void);
void        vk_create_instance(const char** in_surfaceExtensions, uint32_t in_numSurfaceExtensions);
void        vk_destroy_instance(void);
const char* vk_result_string(VkResult in_result);

// --- vk_device.c ---
qboolean vk_device_supported(VkPhysicalDevice in_device, const char** out_reason);
void     vk_create_device(void);
void     vk_destroy_device(void);

// --- vk_swapchain.c ---
void vk_create_swapchain(int in_width, int in_height, qboolean in_vsync);
void vk_destroy_swapchain(void);

// --- helpers ---
void vk_image_barrier(VkCommandBuffer in_cmd, VkImage in_image, VkImageAspectFlags in_aspect, uint32_t in_mips, uint32_t in_layers, VkImageLayout in_oldLayout, VkImageLayout in_newLayout, VkPipelineStageFlags2 in_srcStage, VkAccessFlags2 in_srcAccess, VkPipelineStageFlags2 in_dstStage, VkAccessFlags2 in_dstAccess);
void vk_memory_barrier(VkCommandBuffer in_cmd, VkPipelineStageFlags2 in_srcStage, VkAccessFlags2 in_srcAccess, VkPipelineStageFlags2 in_dstStage, VkAccessFlags2 in_dstAccess);

#define VK_CHECK(call)                                                                       \
    do {                                                                                     \
        VkResult vkCheckResult_ = (call);                                                    \
        if (vkCheckResult_ != VK_SUCCESS) {                                                  \
            ri.Error(ERR_FATAL, "%s failed: %s", #call, vk_result_string(vkCheckResult_));    \
        }                                                                                    \
    } while (0)

#endif  // VK_LOCAL_H
