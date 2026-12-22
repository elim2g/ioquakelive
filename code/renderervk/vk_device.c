/*
 * vk_device.c -- physical device selection, logical device, queue and the
 * VMA allocator.
 */

#include "vk_local.h"

static cvar_t* r_vkDevice;

/*
 * VK_KHR_portability_subset's feature struct (MoltenVK). Recent Vulkan
 * headers no longer carry the provisional extension, but MoltenVK still
 * exposes it, and a device that does must have it enabled with the subset
 * features chained in. The layout is the extension's fixed ABI.
 */
#define VK_PORTABILITY_SUBSET_NAME                   "VK_KHR_portability_subset"
#define VK_STRUCTURE_TYPE_PORTABILITY_SUBSET_FEATURES ((VkStructureType)1000163000)

typedef struct {
    VkStructureType sType;
    void*           pNext;
    VkBool32        constantAlphaColorBlendFactors;
    VkBool32        events;
    VkBool32        imageViewFormatReinterpretation;
    VkBool32        imageViewFormatSwizzle;  // the font atlas reads R8 as (1,1,1,R)
    VkBool32        imageView2DOn3DImage;
    VkBool32        multisampleArrayImage;
    VkBool32        mutableComparisonSamplers;
    VkBool32        pointPolygons;
    VkBool32        samplerMipLodBias;
    VkBool32        separateStencilMaskRef;
    VkBool32        shaderSampleRateInterpolationFunctions;
    VkBool32        tessellationIsolines;
    VkBool32        tessellationPointMode;
    VkBool32        triangleFans;
    VkBool32        vertexAttributeAccessBeyondStride;
} vkPortabilitySubsetFeatures_t;



static qboolean vk_device_has_extension(VkPhysicalDevice in_device, const char* in_name) {
    VkExtensionProperties* props;
    uint32_t               count = 0;
    uint32_t               i;
    qboolean               found = qfalse;

    vkEnumerateDeviceExtensionProperties(in_device, NULL, &count, NULL);
    if (!count) {
        return qfalse;
    }

    props = ri.Malloc((int)(count * sizeof(*props)));
    vkEnumerateDeviceExtensionProperties(in_device, NULL, &count, props);
    for (i = 0; i < count && !found; i++) {
        found = !strcmp(props[i].extensionName, in_name);
    }
    ri.Free(props);

    return found;
}



/*
 * Returns the first queue family that can draw and, when a surface exists,
 * present to it. UINT32_MAX if there is none.
 */
static uint32_t vk_find_queue_family(VkPhysicalDevice in_device) {
    VkQueueFamilyProperties families[32];
    uint32_t                count = 0;
    uint32_t                i;

    vkGetPhysicalDeviceQueueFamilyProperties(in_device, &count, NULL);
    count = MIN(count, (uint32_t)ARRAY_LEN(families));
    vkGetPhysicalDeviceQueueFamilyProperties(in_device, &count, families);

    for (i = 0; i < count; i++) {
        VkBool32 present = VK_TRUE;

        if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            continue;
        }

        if (vk.surface) {
            vkGetPhysicalDeviceSurfaceSupportKHR(in_device, i, vk.surface, &present);
        }

        if (present) {
            return i;
        }
    }

    return UINT32_MAX;
}



/*
 * The renderer's minimum: Vulkan 1.3 with dynamic rendering and
 * synchronization2, a graphics queue, and swapchain support. 1.3 requires
 * the features of any conformant driver; checking still catches
 * non-conformant ones such as MoltenVK's portability subset.
 */
qboolean vk_device_supported(VkPhysicalDevice in_device, const char** out_reason) {
    VkPhysicalDeviceProperties       props;
    VkPhysicalDeviceVulkan13Features features13 = {0};
    VkPhysicalDeviceFeatures2        features = {0};

    vkGetPhysicalDeviceProperties(in_device, &props);
    if (props.apiVersion < VK_API_VERSION_1_3) {
        *out_reason = va("its driver supports Vulkan %u.%u, 1.3 is required", VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
        return qfalse;
    }

    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features.sType   = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext   = &features13;
    vkGetPhysicalDeviceFeatures2(in_device, &features);

    if (!features13.dynamicRendering) {
        *out_reason = "no dynamic rendering";
        return qfalse;
    }

    if (!features13.synchronization2) {
        *out_reason = "no synchronization2";
        return qfalse;
    }

    // the shader compiler turns GLSL discard into one of these, depending on its version
    if (!features13.shaderDemoteToHelperInvocation || !features13.shaderTerminateInvocation) {
        *out_reason = "no shader demote/terminate invocation";
        return qfalse;
    }

    // per-draw descriptors, the GL texture-unit model (core in Vulkan 1.4)
    if (!vk_device_has_extension(in_device, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        *out_reason = "no push descriptors";
        return qfalse;
    }

    if (vk_find_queue_family(in_device) == UINT32_MAX) {
        *out_reason = vk.surface ? "no queue that can draw and present to the window" : "no graphics queue";
        return qfalse;
    }

    if (!vk_device_has_extension(in_device, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        *out_reason = "no swapchain support";
        return qfalse;
    }

    *out_reason = NULL;

    return qtrue;
}



static int vk_device_type_rank(VkPhysicalDeviceType in_type) {
    switch (in_type) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 3;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 1;
        default:                                     return 0;
    }
}



/*
 * r_vkDevice picks a device by index; -1 picks the best usable one, with
 * discrete GPUs ahead of integrated ones. A chosen device that can't be
 * used falls back to automatic selection with a warning.
 */
static VkPhysicalDevice vk_select_physical_device(void) {
    VkPhysicalDevice  devices[16];
    uint32_t          count = 0;
    uint32_t          i;
    VkPhysicalDevice  best = VK_NULL_HANDLE;
    int               bestRank = -1;
    const char*       reason;

    vkEnumeratePhysicalDevices(vk.instance, &count, NULL);
    count = MIN(count, (uint32_t)ARRAY_LEN(devices));
    vkEnumeratePhysicalDevices(vk.instance, &count, devices);

    if (r_vkDevice->integer >= 0) {
        if ((uint32_t)r_vkDevice->integer < count && vk_device_supported(devices[r_vkDevice->integer], &reason)) {
            return devices[r_vkDevice->integer];
        }
        ri.Printf(PRINT_WARNING, "r_vkDevice %d isn't a usable device, choosing automatically\n", r_vkDevice->integer);
    }

    for (i = 0; i < count; i++) {
        VkPhysicalDeviceProperties props;
        int                        rank;

        if (!vk_device_supported(devices[i], &reason)) {
            continue;
        }

        vkGetPhysicalDeviceProperties(devices[i], &props);
        rank = vk_device_type_rank(props.deviceType);
        if (rank > bestRank) {
            best     = devices[i];
            bestRank = rank;
        }
    }

    return best;
}



void vk_create_device(void) {
    VkPhysicalDeviceVulkan13Features features13 = {0};
    VkPhysicalDeviceFeatures2        features = {0};
    VkPhysicalDeviceFeatures         supported;
    vkPortabilitySubsetFeatures_t    subset = {0};
    qboolean                         portability;
    VkDeviceQueueCreateInfo          queueInfo = {0};
    VkDeviceCreateInfo               info = {0};
    VmaVulkanFunctions               vmaFunctions = {0};
    VmaAllocatorCreateInfo           vmaInfo = {0};
    const char*                      extensions[4];
    uint32_t                         numExtensions = 0;
    const float                      priority = 1.0f;

    r_vkDevice = ri.Cvar_Get("r_vkDevice", "-1", CVAR_ARCHIVE | CVAR_LATCH);
    ri.Cvar_SetDescription(r_vkDevice, "Vulkan device to render with, by index as listed at startup. -1 chooses automatically.");

    vk.physicalDevice = vk_select_physical_device();
    if (!vk.physicalDevice) {
        ri.Error(ERR_FATAL, "Vulkan: no device can draw to this window");
    }

    vkGetPhysicalDeviceProperties(vk.physicalDevice, &vk.deviceProperties);
    vk.queueFamily = vk_find_queue_family(vk.physicalDevice);

    extensions[numExtensions++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    extensions[numExtensions++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    portability = vk_device_has_extension(vk.physicalDevice, VK_PORTABILITY_SUBSET_NAME);
    if (portability) {
        extensions[numExtensions++] = VK_PORTABILITY_SUBSET_NAME;
    }

    queueInfo.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = vk.queueFamily;
    queueInfo.queueCount       = 1;
    queueInfo.pQueuePriorities = &priority;

    features13.sType                          = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.dynamicRendering               = VK_TRUE;
    features13.synchronization2               = VK_TRUE;
    features13.shaderDemoteToHelperInvocation = VK_TRUE;
    features13.shaderTerminateInvocation      = VK_TRUE;
    features.sType                            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext                            = &features13;

    // optional: used when present
    vkGetPhysicalDeviceFeatures(vk.physicalDevice, &supported);
    features.features.fillModeNonSolid   = supported.fillModeNonSolid;
    features.features.samplerAnisotropy  = supported.samplerAnisotropy;
    features.features.textureCompressionBC = supported.textureCompressionBC;
    vk.fillModeNonSolid  = supported.fillModeNonSolid;

    // IQM bone indexes arrive as unnormalised bytes read as floats; not every device can fetch them
    {
        VkFormatProperties props;

        vkGetPhysicalDeviceFormatProperties(vk.physicalDevice, VK_FORMAT_R8G8B8A8_USCALED, &props);
        if (!(props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            ri.Printf(PRINT_WARNING, "Vulkan: the device can't fetch R8G8B8A8_USCALED vertices; IQM skeletal models may not draw\n");
        }
    }
    vk.imageViewSwizzle  = qtrue;
    vk.samplerAnisotropy = supported.samplerAnisotropy;
    vk.maxAnisotropy     = vk.deviceProperties.limits.maxSamplerAnisotropy;

    // a portability device gets every subset feature it has
    if (portability) {
        VkPhysicalDeviceFeatures2 query = {0};

        subset.sType = VK_STRUCTURE_TYPE_PORTABILITY_SUBSET_FEATURES;
        query.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query.pNext  = &subset;
        vkGetPhysicalDeviceFeatures2(vk.physicalDevice, &query);
        vk.imageViewSwizzle = subset.imageViewFormatSwizzle;
        subset.pNext     = features13.pNext;
        features13.pNext = &subset;
    }

    info.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext                   = &features;
    info.queueCreateInfoCount    = 1;
    info.pQueueCreateInfos       = &queueInfo;
    info.enabledExtensionCount   = numExtensions;
    info.ppEnabledExtensionNames = extensions;

    VK_CHECK(vkCreateDevice(vk.physicalDevice, &info, NULL, &vk.device));
    volkLoadDevice(vk.device);
    vkGetDeviceQueue(vk.device, vk.queueFamily, 0, &vk.queue);

    vmaFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vmaFunctions.vkGetDeviceProcAddr   = vkGetDeviceProcAddr;

    vmaInfo.vulkanApiVersion = VK_API_VERSION_1_3;
    vmaInfo.physicalDevice   = vk.physicalDevice;
    vmaInfo.device           = vk.device;
    vmaInfo.instance         = vk.instance;
    vmaInfo.pVulkanFunctions = &vmaFunctions;
    VK_CHECK(vmaCreateAllocator(&vmaInfo, &vk.allocator));

    ri.Printf(PRINT_ALL, "Vulkan: using \"%s\", Vulkan %u.%u.%u, driver 0x%08x\n", vk.deviceProperties.deviceName, VK_API_VERSION_MAJOR(vk.deviceProperties.apiVersion), VK_API_VERSION_MINOR(vk.deviceProperties.apiVersion), VK_API_VERSION_PATCH(vk.deviceProperties.apiVersion), vk.deviceProperties.driverVersion);
}



void vk_destroy_device(void) {
    if (vk.allocator) {
        vmaDestroyAllocator(vk.allocator);
        vk.allocator = VK_NULL_HANDLE;
    }

    if (vk.device) {
        vkDestroyDevice(vk.device, NULL);
        vk.device = VK_NULL_HANDLE;
    }

    vk.physicalDevice = VK_NULL_HANDLE;
    vk.queue          = VK_NULL_HANDLE;
}
