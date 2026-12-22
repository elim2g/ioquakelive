/*
 * vk_instance.c -- Vulkan loader, instance, validation messages, and the
 * pre-window probe that decides whether this renderer can run at all.
 */

#ifndef _WIN32
#define _GNU_SOURCE  // dladdr
#include <dlfcn.h>
#endif

#include "vk_local.h"

vkState_t vk;

static cvar_t* r_vkValidation;

static int      s_validationErrors;
static void*    s_vulkanLibrary;                  // set only when opened here, not by volk
static char     s_vulkanLibraryPath[MAX_OSPATH];  // what SDL must load too



/*
 * Loads the Vulkan loader (or MoltenVK) and records its path. On macOS a
 * library shipped inside the app bundle comes first: dlopen of a bare name,
 * which is how volk searches, never looks in the bundle.
 */
static VkResult vk_load_library(void) {
#ifdef __APPLE__
    static const char* bundled[] = {
        "@executable_path/../Frameworks/libvulkan.1.dylib",
        "@executable_path/../Frameworks/libMoltenVK.dylib",
    };
    int i;

    for (i = 0; i < VK_ARRAY_LEN(bundled); i++) {
        PFN_vkGetInstanceProcAddr getInstanceProcAddr;

        s_vulkanLibrary = dlopen(bundled[i], RTLD_NOW | RTLD_LOCAL);
        if (!s_vulkanLibrary) {
            continue;
        }

        getInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(s_vulkanLibrary, "vkGetInstanceProcAddr");
        if (getInstanceProcAddr) {
            volkInitializeCustom(getInstanceProcAddr);
            Q_strncpyz(s_vulkanLibraryPath, bundled[i], sizeof(s_vulkanLibraryPath));
            return VK_SUCCESS;
        }

        dlclose(s_vulkanLibrary);
        s_vulkanLibrary = NULL;
    }
#endif

    if (volkInitialize() != VK_SUCCESS) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

#ifndef _WIN32
    {
        Dl_info info;

        if (dladdr((void*)vkGetInstanceProcAddr, &info) && info.dli_fname) {
            Q_strncpyz(s_vulkanLibraryPath, info.dli_fname, sizeof(s_vulkanLibraryPath));
        }
    }
#endif

    return VK_SUCCESS;
}



void vk_unload_library(void) {
    volkFinalize();

#ifndef _WIN32
    if (s_vulkanLibrary) {
        dlclose(s_vulkanLibrary);
        s_vulkanLibrary = NULL;
    }
#endif

    s_vulkanLibraryPath[0] = 0;
}



/* The library vk_probe loaded, for SDL to load as well; NULL lets SDL choose. */
const char* vk_library_path(void) {
    if (!s_vulkanLibraryPath[0]) {
        return NULL;
    }

    return s_vulkanLibraryPath;
}



static qboolean vk_instance_has_extension(const VkExtensionProperties* in_props, uint32_t in_count, const char* in_name) {
    uint32_t i;

    for (i = 0; i < in_count; i++) {
        if (!strcmp(in_props[i].extensionName, in_name)) {
            return qtrue;
        }
    }

    return qfalse;
}



static qboolean vk_instance_has_layer(const char* in_name) {
    VkLayerProperties* layers;
    uint32_t           count = 0;
    uint32_t           i;
    qboolean           found = qfalse;

    vkEnumerateInstanceLayerProperties(&count, NULL);
    if (!count) {
        return qfalse;
    }

    layers = ri.Malloc((int)(count * sizeof(*layers)));
    vkEnumerateInstanceLayerProperties(&count, layers);
    for (i = 0; i < count && !found; i++) {
        found = !strcmp(layers[i].layerName, in_name);
    }
    ri.Free(layers);

    return found;
}



static VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT in_severity, VkDebugUtilsMessageTypeFlagsEXT in_types, const VkDebugUtilsMessengerCallbackDataEXT* in_data, void* in_user) {
    if (in_severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        s_validationErrors++;
        ri.Printf(PRINT_ERROR, "Vulkan: %s\n", in_data->pMessage);
    } else if (in_severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        ri.Printf(PRINT_WARNING, "Vulkan: %s\n", in_data->pMessage);
    } else {
        ri.Printf(PRINT_DEVELOPER, "Vulkan: %s\n", in_data->pMessage);
    }

    return VK_FALSE;
}



/*
 * Creates an instance with the given extensions, enabling portability
 * enumeration where the loader offers it (MoltenVK is only listed with it).
 * Returns VK_SUCCESS or the creation error; never fatal.
 */
static VkResult vk_try_create_instance(const char** in_extensions, uint32_t in_numExtensions, qboolean in_validation, VkInstance* out_instance) {
    VkApplicationInfo      app = {0};
    VkInstanceCreateInfo   info = {0};
    VkExtensionProperties* available;
    uint32_t               numAvailable = 0;
    const char*            extensions[16];
    uint32_t               numExtensions = 0;
    const char*            validationLayer = "VK_LAYER_KHRONOS_validation";
    uint32_t               i;
    VkResult               result;

    vkEnumerateInstanceExtensionProperties(NULL, &numAvailable, NULL);
    available = ri.Malloc((int)((numAvailable ? numAvailable : 1) * sizeof(*available)));
    vkEnumerateInstanceExtensionProperties(NULL, &numAvailable, available);

    // two slots stay free for the portability and debug extensions below
    for (i = 0; i < in_numExtensions && numExtensions < ARRAY_LEN(extensions) - 2; i++) {
        extensions[numExtensions++] = in_extensions[i];
    }

    if (vk_instance_has_extension(available, numAvailable, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions[numExtensions++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }

    if (in_validation && vk_instance_has_extension(available, numAvailable, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        extensions[numExtensions++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    }

    ri.Free(available);

    app.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName   = "ioquakelive";
    app.applicationVersion = 1;
    app.pEngineName        = "ioquakelive";
    app.engineVersion      = 1;
    app.apiVersion         = VK_API_VERSION_1_3;

    info.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo        = &app;
    info.enabledExtensionCount   = numExtensions;
    info.ppEnabledExtensionNames = extensions;

    if (in_validation) {
        info.enabledLayerCount   = 1;
        info.ppEnabledLayerNames = &validationLayer;
    }

    result = vkCreateInstance(&info, NULL, out_instance);

    return result;
}



/*
 * Decides, before any window exists, whether this machine can run the
 * Vulkan renderer: a 1.3 loader and at least one 1.3 device with the
 * features we require. Prints one line per device explaining the verdict.
 * On failure everything it loaded is released, so the engine can unload
 * this library and fall back to OpenGL.
 */
qboolean vk_probe(void) {
    VkInstance        instance = VK_NULL_HANDLE;
    VkPhysicalDevice* devices;
    uint32_t          numDevices = 0;
    uint32_t          i;
    uint32_t          loaderVersion;
    qboolean          usable = qfalse;
    VkResult          result;

    if (ri.Cvar_VariableIntegerValue("r_vkSimulateNoDevice")) {
        ri.Printf(PRINT_ALL, "Vulkan: r_vkSimulateNoDevice is set, reporting no usable device\n");
        return qfalse;
    }

    if (vk_load_library() != VK_SUCCESS) {
        ri.Printf(PRINT_ALL, "Vulkan: no Vulkan loader installed\n");
        return qfalse;
    }

    loaderVersion = volkGetInstanceVersion();
    if (loaderVersion < VK_API_VERSION_1_3) {
        ri.Printf(PRINT_ALL, "Vulkan: loader supports %u.%u, 1.3 is required\n", VK_API_VERSION_MAJOR(loaderVersion), VK_API_VERSION_MINOR(loaderVersion));
        vk_unload_library();
        return qfalse;
    }

    result = vk_try_create_instance(NULL, 0, qfalse, &instance);
    if (result != VK_SUCCESS) {
        ri.Printf(PRINT_ALL, "Vulkan: couldn't create an instance: %s\n", vk_result_string(result));
        vk_unload_library();
        return qfalse;
    }

    volkLoadInstanceOnly(instance);

    vkEnumeratePhysicalDevices(instance, &numDevices, NULL);
    devices = ri.Malloc((int)((numDevices ? numDevices : 1) * sizeof(*devices)));
    vkEnumeratePhysicalDevices(instance, &numDevices, devices);

    for (i = 0; i < numDevices; i++) {
        VkPhysicalDeviceProperties props;
        const char*                reason;

        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (vk_device_supported(devices[i], &reason)) {
            ri.Printf(PRINT_ALL, "Vulkan: device %u \"%s\" is usable\n", i, props.deviceName);
            usable = qtrue;
        } else {
            ri.Printf(PRINT_ALL, "Vulkan: device %u \"%s\" can't be used: %s\n", i, props.deviceName, reason);
        }
    }

    if (!numDevices) {
        ri.Printf(PRINT_ALL, "Vulkan: no devices found\n");
    }

    ri.Free(devices);
    vkDestroyInstance(instance, NULL);

    if (!usable) {
        vk_unload_library();
    }

    return usable;
}



void vk_create_instance(const char** in_surfaceExtensions, uint32_t in_numSurfaceExtensions) {
    VkResult result;
    qboolean validation;

    r_vkValidation = ri.Cvar_Get("r_vkValidation", "0", CVAR_ARCHIVE | CVAR_LATCH);
    ri.Cvar_SetDescription(r_vkValidation, "Enable the Vulkan validation layer (needs the Vulkan SDK). For development.");

    s_validationErrors = 0;

    validation = r_vkValidation->integer && vk_instance_has_layer("VK_LAYER_KHRONOS_validation");
    if (r_vkValidation->integer && !validation) {
        ri.Printf(PRINT_WARNING, "r_vkValidation is set but VK_LAYER_KHRONOS_validation is not installed\n");
    }

    result = vk_try_create_instance(in_surfaceExtensions, in_numSurfaceExtensions, validation, &vk.instance);
    if (result != VK_SUCCESS) {
        ri.Error(ERR_FATAL, "Vulkan: couldn't create an instance: %s", vk_result_string(result));
    }

    volkLoadInstanceOnly(vk.instance);

    if (validation && vkCreateDebugUtilsMessengerEXT) {
        VkDebugUtilsMessengerCreateInfoEXT info = {0};

        info.sType           = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        info.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        info.pfnUserCallback = vk_debug_callback;

        VK_CHECK(vkCreateDebugUtilsMessengerEXT(vk.instance, &info, NULL, &vk.debugMessenger));
        ri.Printf(PRINT_ALL, "Vulkan: validation enabled\n");
    }
}



void vk_destroy_instance(void) {
    if (vk.surface) {
        vkDestroySurfaceKHR(vk.instance, vk.surface, NULL);
        vk.surface = VK_NULL_HANDLE;
    }

    if (vk.debugMessenger) {
        vkDestroyDebugUtilsMessengerEXT(vk.instance, vk.debugMessenger, NULL);
        vk.debugMessenger = VK_NULL_HANDLE;
        ri.Printf(PRINT_ALL, "Vulkan: %d validation errors this session\n", s_validationErrors);
    }

    if (vk.instance) {
        vkDestroyInstance(vk.instance, NULL);
        vk.instance = VK_NULL_HANDLE;
    }
}



const char* vk_result_string(VkResult in_result) {
    switch (in_result) {
        case VK_SUCCESS:                        return "VK_SUCCESS";
        case VK_NOT_READY:                      return "VK_NOT_READY";
        case VK_TIMEOUT:                        return "VK_TIMEOUT";
        case VK_SUBOPTIMAL_KHR:                 return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_HOST_MEMORY:       return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:     return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:    return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST:              return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_LAYER_NOT_PRESENT:        return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT:    return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:      return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER:      return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_SURFACE_LOST_KHR:         return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR:          return "VK_ERROR_OUT_OF_DATE_KHR";
        default:                                return va("VkResult %d", (int)in_result);
    }
}
