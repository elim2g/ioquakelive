/*
 * vk_vma.cpp -- the one C++ translation unit: VulkanMemoryAllocator's
 * implementation. Function pointers come from volk at allocator creation
 * (see vk_create_device), so VMA links against no Vulkan library itself.
 */

#include "volk.h"

#define VMA_STATIC_VULKAN_FUNCTIONS  0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include "vk_mem_alloc.h"
