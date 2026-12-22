/*
 * vk_swapchain.c -- surface format and present mode choice, swapchain
 * creation and recreation.
 */

#include "vk_local.h"



/*
 * UNORM, not SRGB: Q3 shaders, lightmaps and overbright all work in gamma
 * space, exactly as the GL default framebuffer does.
 */
static VkSurfaceFormatKHR vk_choose_surface_format(void) {
    VkSurfaceFormatKHR formats[64];
    uint32_t           count = 0;
    uint32_t           i;

    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physicalDevice, vk.surface, &count, NULL));
    count = MIN(count, (uint32_t)ARRAY_LEN(formats));
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physicalDevice, vk.surface, &count, formats);  // VK_INCOMPLETE is fine
    if (!count) {
        ri.Error(ERR_FATAL, "Vulkan: the window surface offers no formats");
    }

    for (i = 0; i < count; i++) {
        if ((formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) && formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            return formats[i];
        }
    }

    return formats[0];
}



/*
 * r_swapInterval 0 means no vsync: IMMEDIATE (tearing, lowest latency),
 * else MAILBOX, else FIFO. 1 means FIFO, which every device supports.
 */
static VkPresentModeKHR vk_choose_present_mode(qboolean in_vsync) {
    VkPresentModeKHR modes[16];
    uint32_t         count = 0;
    uint32_t         i;
    qboolean         hasImmediate = qfalse;
    qboolean         hasMailbox = qfalse;

    if (in_vsync) {
        return VK_PRESENT_MODE_FIFO_KHR;
    }

    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physicalDevice, vk.surface, &count, NULL));
    count = MIN(count, (uint32_t)ARRAY_LEN(modes));
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physicalDevice, vk.surface, &count, modes);  // VK_INCOMPLETE is fine
    for (i = 0; i < count; i++) {
        hasImmediate |= modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
        hasMailbox   |= modes[i] == VK_PRESENT_MODE_MAILBOX_KHR;
    }

    if (hasImmediate) {
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    if (hasMailbox) {
        return VK_PRESENT_MODE_MAILBOX_KHR;
    }

    return VK_PRESENT_MODE_FIFO_KHR;
}



/* Opaque where the compositor allows it, otherwise the first mode offered. */
static VkCompositeAlphaFlagBitsKHR vk_choose_composite_alpha(VkCompositeAlphaFlagsKHR in_supported) {
    static const VkCompositeAlphaFlagBitsKHR preference[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    int i;

    for (i = 0; i < VK_ARRAY_LEN(preference); i++) {
        if (in_supported & preference[i]) {
            return preference[i];
        }
    }

    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}



static const char* vk_present_mode_name(VkPresentModeKHR in_mode) {
    switch (in_mode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
        case VK_PRESENT_MODE_MAILBOX_KHR:   return "mailbox";
        case VK_PRESENT_MODE_FIFO_KHR:      return "fifo";
        default:                            return "other";
    }
}



static void vk_destroy_swapchain_views(void) {
    uint32_t i;

    for (i = 0; i < vk.swapchainImageCount; i++) {
        vkDestroyImageView(vk.device, vk.swapchainViews[i], NULL);
        vkDestroySemaphore(vk.device, vk.renderFinished[i], NULL);
        vk.swapchainViews[i] = VK_NULL_HANDLE;
        vk.renderFinished[i] = VK_NULL_HANDLE;
    }

    vk.swapchainImageCount = 0;
}



/*
 * Creates the swapchain, replacing any existing one; the device must be idle.
 * A window with no area (minimised) leaves no swapchain and marks it stale:
 * frames are still drawn into renderFbo but not presented until it comes back.
 */
void vk_create_swapchain(int in_width, int in_height, qboolean in_vsync) {
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR       format;
    VkSwapchainCreateInfoKHR info = {0};
    VkSwapchainKHR           oldSwapchain = vk.swapchain;
    VkExtent2D               extent;
    uint32_t                 imageCount;
    uint32_t                 i;

    vk.swapchainDrawableWidth  = in_width;
    vk.swapchainDrawableHeight = in_height;

    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physicalDevice, vk.surface, &caps));

    if (caps.currentExtent.width != UINT32_MAX) {
        extent = caps.currentExtent;
    } else {
        extent.width  = MAX(caps.minImageExtent.width, MIN(caps.maxImageExtent.width, (uint32_t)in_width));
        extent.height = MAX(caps.minImageExtent.height, MIN(caps.maxImageExtent.height, (uint32_t)in_height));
    }

    vk_destroy_swapchain_views();

    if (!extent.width || !extent.height) {
        if (oldSwapchain) {
            vkDestroySwapchainKHR(vk.device, oldSwapchain, NULL);
        }
        vk.swapchain      = VK_NULL_HANDLE;
        vk.swapchainStale = qtrue;
        return;
    }

    format     = vk_choose_surface_format();
    imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && imageCount > caps.maxImageCount) {
        imageCount = caps.maxImageCount;
    }
    if (imageCount > VK_MAX_SWAPCHAIN_IMAGES) {
        imageCount = VK_MAX_SWAPCHAIN_IMAGES;
    }

    info.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface          = vk.surface;
    info.minImageCount    = imageCount;
    info.imageFormat      = format.format;
    info.imageColorSpace  = format.colorSpace;
    info.imageExtent      = extent;
    info.imageArrayLayers = 1;
    info.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (caps.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform     = caps.currentTransform;
    info.compositeAlpha   = vk_choose_composite_alpha(caps.supportedCompositeAlpha);
    info.presentMode      = vk_choose_present_mode(in_vsync);
    info.clipped          = VK_TRUE;
    info.oldSwapchain     = oldSwapchain;

    VK_CHECK(vkCreateSwapchainKHR(vk.device, &info, NULL, &vk.swapchain));
    if (oldSwapchain) {
        vkDestroySwapchainKHR(vk.device, oldSwapchain, NULL);
    }

    vk.swapchainFormat = format.format;
    vk.swapchainExtent = extent;
    vk.presentMode     = info.presentMode;
    vk.swapchainStale  = qfalse;

    VK_CHECK(vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &vk.swapchainImageCount, NULL));
    if (vk.swapchainImageCount > VK_MAX_SWAPCHAIN_IMAGES) {
        ri.Error(ERR_FATAL, "Vulkan: the driver created %u swapchain images, at most %d are supported", vk.swapchainImageCount, VK_MAX_SWAPCHAIN_IMAGES);
    }
    VK_CHECK(vkGetSwapchainImagesKHR(vk.device, vk.swapchain, &vk.swapchainImageCount, vk.swapchainImages));

    for (i = 0; i < vk.swapchainImageCount; i++) {
        VkImageViewCreateInfo viewInfo = {0};
        VkSemaphoreCreateInfo semInfo = {0};

        viewInfo.sType                       = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image                       = vk.swapchainImages[i];
        viewInfo.viewType                    = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format                      = vk.swapchainFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(vk.device, &viewInfo, NULL, &vk.swapchainViews[i]));

        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VK_CHECK(vkCreateSemaphore(vk.device, &semInfo, NULL, &vk.renderFinished[i]));
    }

    ri.Printf(PRINT_ALL, "Vulkan: swapchain %ux%u, %u images, %s present\n", extent.width, extent.height, vk.swapchainImageCount, vk_present_mode_name(vk.presentMode));
}



void vk_destroy_swapchain(void) {
    vk_destroy_swapchain_views();

    if (vk.swapchain) {
        vkDestroySwapchainKHR(vk.device, vk.swapchain, NULL);
        vk.swapchain = VK_NULL_HANDLE;
    }
}
