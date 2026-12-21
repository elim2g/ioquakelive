/*
 * vk_local.h -- Vulkan back end: instance, device, swapchain and frames.
 *
 * Knows nothing about the Q3 front end; the front end drives it through the
 * functions declared here.
 */

#ifndef VK_LOCAL_H
#define VK_LOCAL_H

#include "../qcommon/q_shared.h"
#include "../renderercommon/tr_public.h"

#include "volk.h"

#define VMA_STATIC_VULKAN_FUNCTIONS  0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include "vk_mem_alloc.h"

#define VK_MAX_FRAMES_IN_FLIGHT   3
#define VK_MAX_SWAPCHAIN_IMAGES   8

typedef struct {
    VkCommandPool   commandPool;
    VkCommandBuffer commandBuffer;
    VkFence         inFlight;       // signalled when this slot's last submit retires
    VkSemaphore     imageAcquired;  // signalled by vkAcquireNextImageKHR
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

    // --- Frames in flight ---
    vkFrame_t frames[VK_MAX_FRAMES_IN_FLIGHT];
    int       framesInFlight;
    int       frameIndex;
    uint32_t  imageIndex;
    qboolean  frameStarted;  // an image was acquired and the command buffer is recording
} vkState_t;

extern vkState_t vk;
extern refimport_t ri;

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
void vk_destroy_device(void);

// --- vk_swapchain.c ---
void vk_create_swapchain(int in_width, int in_height, qboolean in_vsync);
void vk_destroy_swapchain(void);

// --- vk_frame.c ---
void vk_create_frames(int in_count);
void vk_destroy_frames(void);
void vk_begin_frame(const float in_clearColor[4]);
void vk_end_frame(void);
void vk_discard_frame(void);

#define VK_CHECK(call)                                                                       \
    do {                                                                                     \
        VkResult vkCheckResult_ = (call);                                                    \
        if (vkCheckResult_ != VK_SUCCESS) {                                                  \
            ri.Error(ERR_FATAL, "%s failed: %s", #call, vk_result_string(vkCheckResult_));    \
        }                                                                                    \
    } while (0)

#endif  // VK_LOCAL_H
