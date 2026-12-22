/*
 * vk_image.c -- images: the slot table behind image_t.texnum, GL format
 * mapping, layout transitions, samplers and uploads.
 *
 * Sampled images rest in SHADER_READ_ONLY_OPTIMAL between uses. Uploads go
 * through the upload batch (vk_upload.c); render targets change layout only
 * in the frame's own command buffer (vk_state.c).
 */

#include "tr_local.h"
#include "vk_local.h"

#define VK_MAX_SAMPLERS 256  // one per filter, clamp and anisotropy combination in use

typedef struct {
    int       minFilter, magFilter;  // GL filter enums
    qboolean  clamp;
    float     anisotropy;
    float     maxLod;
    VkSampler sampler;
} vkSamplerEntry_t;

vkImage_t vk_images[VK_MAX_IMAGES];

static vkSamplerEntry_t s_samplers[VK_MAX_SAMPLERS];
static int              s_numSamplers;



void vk_image_init(void) {
    Com_Memset(vk_images, 0, sizeof(vk_images));
    Com_Memset(s_samplers, 0, sizeof(s_samplers));
    s_numSamplers = 0;

    vk_images[0].inUse = qtrue;  // texnum 0 means "no texture", as in GL
}



static void vk_image_destroy_now(int in_slot) {
    vkImage_t* image = &vk_images[in_slot];
    int        i;

    for (i = 0; i < 6; i++) {
        if (image->faceViews[i]) {
            vkDestroyImageView(vk.device, image->faceViews[i], NULL);
        }
    }
    if (image->view) {
        vkDestroyImageView(vk.device, image->view, NULL);
    }
    if (image->image) {
        vmaDestroyImage(vk.allocator, image->image, image->allocation);
    }

    Com_Memset(image, 0, sizeof(*image));
}



/* The device must be idle. */
void vk_image_shutdown(void) {
    int i;

    for (i = 1; i < VK_MAX_IMAGES; i++) {
        if (vk_images[i].inUse) {
            vk_image_destroy_now(i);
        }
    }

    for (i = 0; i < s_numSamplers; i++) {
        vkDestroySampler(vk.device, s_samplers[i].sampler, NULL);
    }

    Com_Memset(s_samplers, 0, sizeof(s_samplers));
    s_numSamplers = 0;
}



int vk_image_alloc_slot(void) {
    int i;

    for (i = 1; i < VK_MAX_IMAGES; i++) {
        if (!vk_images[i].inUse) {
            Com_Memset(&vk_images[i], 0, sizeof(vk_images[i]));
            vk_images[i].inUse = qtrue;
            return i;
        }
    }

    ri.Error(ERR_DROP, "Vulkan: out of image slots (%d)", VK_MAX_IMAGES);
    return 0;
}



/* Called through the deferred-deletion queue once no frame can still use the image. */
void vk_image_release_slot(int in_slot) {
    if (in_slot > 0 && in_slot < VK_MAX_IMAGES && vk_images[in_slot].inUse) {
        vk_image_destroy_now(in_slot);
    }
}



VkImageLayout vk_image_resting_layout(const vkImage_t* in_image) {
    if (in_image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        if (in_image->usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        }
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }

    if (in_image->usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}



/* The stages and accesses that use an image in a given layout. */
static void vk_layout_scope(VkImageLayout in_layout, VkPipelineStageFlags2* out_stages, VkAccessFlags2* out_access) {
    switch (in_layout) {
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            *out_stages = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
            *out_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            *out_stages = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT;
            *out_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            *out_stages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            *out_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            if (in_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                *out_stages |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                *out_access |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            }
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            *out_stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            *out_access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            *out_stages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            *out_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            *out_stages = VK_PIPELINE_STAGE_2_NONE;
            *out_access = 0;
            break;
        case VK_IMAGE_LAYOUT_UNDEFINED:
        default:
            *out_stages = VK_PIPELINE_STAGE_2_NONE;
            *out_access = 0;
            break;
    }
}



/* Records a transition of the whole image from its tracked layout. */
void vk_image_transition(VkCommandBuffer in_cmd, int in_slot, VkImageLayout in_newLayout) {
    vkImage_t*            image = &vk_images[in_slot];
    VkPipelineStageFlags2 srcStages, dstStages;
    VkAccessFlags2        srcAccess, dstAccess;

    if (image->layout == in_newLayout) {
        return;
    }

    vk_layout_scope(image->layout, &srcStages, &srcAccess);
    vk_layout_scope(in_newLayout, &dstStages, &dstAccess);

    // reads need no availability, but must finish before a later write: keep the stages
    if (!(srcAccess & (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT))) {
        srcAccess = 0;
    }

    vk_image_barrier(in_cmd, image->image, image->aspect, image->mipLevels, image->layers, image->layout, in_newLayout, srcStages, srcAccess, dstStages, dstAccess);
    image->layout = in_newLayout;
}



void vk_image_create_slot(int in_slot, uint32_t in_width, uint32_t in_height, uint32_t in_mips, uint32_t in_layers, qboolean in_cube, VkFormat in_format, VkImageUsageFlags in_usage, const VkComponentMapping* in_swizzle) {
    vkImage_t*              image = &vk_images[in_slot];
    VkImageCreateInfo       info = {0};
    VmaAllocationCreateInfo allocInfo = {0};
    VkImageViewCreateInfo   viewInfo = {0};
    qboolean                depth;

    depth = in_format == VK_FORMAT_D32_SFLOAT || in_format == VK_FORMAT_D32_SFLOAT_S8_UINT || in_format == VK_FORMAT_D24_UNORM_S8_UINT || in_format == VK_FORMAT_D16_UNORM;

    info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.flags         = in_cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    info.imageType     = VK_IMAGE_TYPE_2D;
    info.format        = in_format;
    info.extent.width  = in_width;
    info.extent.height = in_height;
    info.extent.depth  = 1;
    info.mipLevels     = in_mips;
    info.arrayLayers   = in_layers;
    info.samples       = VK_SAMPLE_COUNT_1_BIT;
    info.tiling        = VK_IMAGE_TILING_OPTIMAL;
    info.usage         = in_usage;
    info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (in_usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    VK_CHECK(vmaCreateImage(vk.allocator, &info, &allocInfo, &image->image, &image->allocation, NULL));

    image->format       = in_format;
    image->aspect       = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    image->usage        = in_usage;
    image->width        = in_width;
    image->height       = in_height;
    image->mipLevels    = in_mips;
    image->layers       = in_layers;
    image->cube         = in_cube;
    {
        VkFormatProperties props;

        vkGetPhysicalDeviceFormatProperties(vk.physicalDevice, in_format, &props);
        image->linearFilter = (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    }
    image->layout       = VK_IMAGE_LAYOUT_UNDEFINED;

    if (in_format == VK_FORMAT_D32_SFLOAT_S8_UINT || in_format == VK_FORMAT_D24_UNORM_S8_UINT) {
        image->aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }

    viewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image                           = image->image;
    viewInfo.viewType                        = in_cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format                          = in_format;
    viewInfo.subresourceRange.aspectMask     = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;  // sampling reads depth only
    viewInfo.subresourceRange.levelCount     = in_mips;
    viewInfo.subresourceRange.layerCount     = in_layers;
    if (in_swizzle) {
        viewInfo.components = *in_swizzle;
    }
    VK_CHECK(vkCreateImageView(vk.device, &viewInfo, NULL, &image->view));

    // a cube render target needs a 2D view of each face to render into
    if (in_cube && (in_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        int face;

        for (face = 0; face < 6; face++) {
            viewInfo.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.subresourceRange.levelCount     = 1;
            viewInfo.subresourceRange.baseArrayLayer = face;
            viewInfo.subresourceRange.layerCount     = 1;
            VK_CHECK(vkCreateImageView(vk.device, &viewInfo, NULL, &image->faceViews[face]));
        }
    }

    // its resting layout before first use; uploads move it through TRANSFER_DST from there
    vk_image_transition(vk_upload_cmd(), in_slot, vk_image_resting_layout(image));
}



/* Samplers are few and long-lived: a linear search of a small table is enough. */
VkSampler vk_image_sampler(int in_minFilter, int in_magFilter, qboolean in_clamp, float in_anisotropy, float in_maxLod) {
    VkSamplerCreateInfo info = {0};
    vkSamplerEntry_t*   entry;
    int                 i;

    for (i = 0; i < s_numSamplers; i++) {
        entry = &s_samplers[i];
        if (entry->minFilter == in_minFilter && entry->magFilter == in_magFilter && entry->clamp == in_clamp && entry->anisotropy == in_anisotropy && entry->maxLod == in_maxLod) {
            return entry->sampler;
        }
    }

    if (s_numSamplers == VK_MAX_SAMPLERS) {
        ri.Error(ERR_DROP, "Vulkan: out of sampler slots");
    }

    entry = &s_samplers[s_numSamplers++];
    entry->minFilter  = in_minFilter;
    entry->magFilter  = in_magFilter;
    entry->clamp      = in_clamp;
    entry->anisotropy = in_anisotropy;
    entry->maxLod     = in_maxLod;

    info.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter    = (in_magFilter == GL_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.addressModeU = in_clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    info.addressModeV = info.addressModeU;
    info.addressModeW = info.addressModeU;
    info.minLod       = 0.0f;
    info.maxLod       = in_maxLod;

    switch (in_minFilter) {
        case GL_NEAREST:
            info.minFilter  = VK_FILTER_NEAREST;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            info.maxLod     = 0.0f;  // GL samples only the base level without a mipmap filter
            break;
        case GL_LINEAR:
            info.minFilter  = VK_FILTER_LINEAR;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            info.maxLod     = 0.0f;
            break;
        case GL_NEAREST_MIPMAP_NEAREST:
            info.minFilter  = VK_FILTER_NEAREST;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case GL_LINEAR_MIPMAP_NEAREST:
            info.minFilter  = VK_FILTER_LINEAR;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case GL_NEAREST_MIPMAP_LINEAR:
            info.minFilter  = VK_FILTER_NEAREST;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
        case GL_LINEAR_MIPMAP_LINEAR:
        default:
            info.minFilter  = VK_FILTER_LINEAR;
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
    }

    if (in_anisotropy > 1.0f && vk.samplerAnisotropy) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy    = MIN(in_anisotropy, vk.maxAnisotropy);
    }

    VK_CHECK(vkCreateSampler(vk.device, &info, NULL, &entry->sampler));

    return entry->sampler;
}



/*
 * GL internal format to the Vulkan format it is stored in. The CPU side
 * always holds 8-bit images as RGBA (the GL internal format only told the
 * driver how to store them), so every 8-bit colour format is RGBA8.
 * Float targets keep their precision: an unknown format is reported, not
 * silently narrowed.
 */
static VkFormat vk_format_from_gl(int in_internalFormat) {
    switch (in_internalFormat) {
        case 0:
        case GL_RGBA:
        case GL_RGB:
        case GL_RGBA8:
        case GL_RGB8:
        case GL_RGB5:
        case GL_RGBA4:
        case GL_LUMINANCE8:
        case GL_LUMINANCE8_ALPHA8:                return VK_FORMAT_R8G8B8A8_UNORM;
        case GL_RGBA16F:
        case GL_RGB16F:                           return VK_FORMAT_R16G16B16A16_SFLOAT;
        case GL_RGBA16:                           return VK_FORMAT_R16G16B16A16_UNORM;
        case GL_RGBA32F:
        case GL_RGB32F:                           return VK_FORMAT_R32G32B32A32_SFLOAT;
        case GL_R32F:                             return VK_FORMAT_R32_SFLOAT;
        case GL_R16F:                             return VK_FORMAT_R16_SFLOAT;
        case GL_RG16F:                            return VK_FORMAT_R16G16_SFLOAT;
        case GL_R8:                               return VK_FORMAT_R8_UNORM;
        case GL_SRGB_EXT:
        case GL_SRGB8_EXT:
        case GL_SRGB_ALPHA_EXT:
        case GL_SRGB8_ALPHA8_EXT:                 return VK_FORMAT_R8G8B8A8_SRGB;
        case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:     return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:    return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:    return VK_FORMAT_BC2_UNORM_BLOCK;
        case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:    return VK_FORMAT_BC3_UNORM_BLOCK;
        case GL_COMPRESSED_SRGB_S3TC_DXT1_EXT:    return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT: return VK_FORMAT_BC2_SRGB_BLOCK;
        case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT: return VK_FORMAT_BC3_SRGB_BLOCK;
        case GL_COMPRESSED_RED_RGTC1:             return VK_FORMAT_BC4_UNORM_BLOCK;
        case GL_COMPRESSED_SIGNED_RED_RGTC1:      return VK_FORMAT_BC4_SNORM_BLOCK;
        case GL_COMPRESSED_RG_RGTC2:              return VK_FORMAT_BC5_UNORM_BLOCK;
        case GL_COMPRESSED_SIGNED_RG_RGTC2:       return VK_FORMAT_BC5_SNORM_BLOCK;
        case GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_ARB: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT_ARB:   return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case GL_COMPRESSED_RGBA_BPTC_UNORM_ARB:   return VK_FORMAT_BC7_UNORM_BLOCK;
        case GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM_ARB: return VK_FORMAT_BC7_SRGB_BLOCK;
        case GL_DEPTH_COMPONENT16_ARB:
        case GL_DEPTH_COMPONENT24_ARB:
        case GL_DEPTH_COMPONENT32_ARB:
        case GL_DEPTH_COMPONENT:                  return VK_FORMAT_D32_SFLOAT;
        default:
            ri.Printf(PRINT_WARNING, "Vulkan: GL internal format 0x%x has no Vulkan equivalent, using RGBA8\n", (unsigned)in_internalFormat);
            return VK_FORMAT_R8G8B8A8_UNORM;
    }
}



static VkFormat vk_depth_stencil_format(void) {
    static const VkFormat candidates[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
    VkFormatProperties    props;
    int                   i;

    for (i = 0; i < VK_ARRAY_LEN(candidates); i++) {
        vkGetPhysicalDeviceFormatProperties(vk.physicalDevice, candidates[i], &props);
        if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            return candidates[i];
        }
    }

    return VK_FORMAT_D32_SFLOAT_S8_UINT;
}



/* Creates an image in a new slot. Contents are undefined until uploaded or rendered. */
int vk_image_create(int in_width, int in_height, int in_mips, int in_internalFormat, uint32_t in_vkFlags) {
    VkImageUsageFlags  usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkComponentMapping coverage = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R};
    VkFormat           format = vk_format_from_gl(in_internalFormat);
    qboolean           cube = (in_vkFlags & VK_IMAGE_CUBE) != 0;
    int                slot;

    // block-compressed formats can't be rendered to
    if ((in_vkFlags & VK_IMAGE_COLOR_TARGET) && !(format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && format <= VK_FORMAT_BC7_SRGB_BLOCK)) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (in_vkFlags & VK_IMAGE_DEPTH_TARGET) {
        usage  = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        format = (in_vkFlags & VK_IMAGE_STENCIL) ? vk_depth_stencil_format() : VK_FORMAT_D32_SFLOAT;
    }

    // without view swizzles (MoltenVK by default), coverage is stored expanded instead
    if ((in_vkFlags & VK_IMAGE_COVERAGE) && !vk.imageViewSwizzle) {
        slot = vk_image_alloc_slot();
        vk_image_create_slot(slot, in_width, in_height, MAX(in_mips, 1), cube ? 6 : 1, cube, VK_FORMAT_R8G8B8A8_UNORM, usage, NULL);
        vk_images[slot].expandCoverage = qtrue;
        return slot;
    }

    slot = vk_image_alloc_slot();
    vk_image_create_slot(slot, in_width, in_height, MAX(in_mips, 1), cube ? 6 : 1, cube, format, usage, (in_vkFlags & VK_IMAGE_COVERAGE) ? &coverage : NULL);

    return slot;
}



/* Destroys a slot's image once the frames that may use it are done. */
void vk_image_destroy(int in_slot) {
    if (in_slot) {
        vk_defer_delete(VK_DELETE_IMAGE_SLOT, in_slot);
    }
}



/* Creates the Vulkan image behind an image_t. */
void vk_image_alloc(image_t* io_image, int in_width, int in_height, int in_mips, int in_internalFormat, uint32_t in_vkFlags) {
    vk_image_free(io_image);
    io_image->texnum = vk_image_create(in_width, in_height, in_mips, in_internalFormat, in_vkFlags);
    vk_state_textures_changed();
}



void vk_image_free(image_t* io_image) {
    vk_image_destroy(io_image->texnum);
    io_image->texnum = 0;
    vk_state_textures_changed();
}



/* Bytes per texel of the uncompressed formats vk_format_from_gl produces. */
static int vk_texel_size(VkFormat in_format) {
    switch (in_format) {
        case VK_FORMAT_R8_UNORM:            return 1;
        case VK_FORMAT_R16_SFLOAT:          return 2;
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R32_SFLOAT:          return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_UNORM:  return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        default:                            return 4;
    }
}



/*
 * Copies a rectangle of one mip of one face from client memory. The source
 * must already be in the image's own texel format (RGBA8 for colour, R8 for
 * the font atlas, RGBA16F as GL_HALF_FLOAT); in_rowLength is the source row
 * pitch in texels, or 0 for tightly packed rows.
 */
void vk_image_upload(image_t* in_image, int in_face, int in_mip, int in_x, int in_y, int in_width, int in_height, int in_dataFormat, int in_dataType, int in_rowLength, const void* in_data) {
    vkImage_t*        image = &vk_images[in_image->texnum];
    VkBufferImageCopy region = {0};
    VkBuffer          staging;
    VkDeviceSize      offset;
    int               texel = vk_texel_size(image->format);
    int               srcTexel = image->expandCoverage ? 1 : texel;
    int               rowBytes = in_width * texel;
    int               srcPitch = (in_rowLength ? in_rowLength : in_width) * srcTexel;
    byte*             dst;
    const byte*       src = in_data;
    int               row, x;

    if (!in_image->texnum || in_width <= 0 || in_height <= 0) {
        return;
    }

    if (image->expandCoverage && (in_dataFormat != GL_RED || in_dataType != GL_UNSIGNED_BYTE)) {
        ri.Error(ERR_DROP, "vk_image_upload: %s: coverage images take single-channel bytes", in_image->imgName);
    }
    if (!image->expandCoverage && (image->format == VK_FORMAT_R8G8B8A8_UNORM || image->format == VK_FORMAT_R8G8B8A8_SRGB)) {
        if (in_dataFormat != GL_RGBA || in_dataType != GL_UNSIGNED_BYTE) {
            ri.Error(ERR_DROP, "vk_image_upload: %s: unsupported source format 0x%x/0x%x", in_image->imgName, (unsigned)in_dataFormat, (unsigned)in_dataType);
        }
    }

    dst = vk_upload_stage((VkDeviceSize)rowBytes * in_height, texel, &staging, &offset);
    for (row = 0; row < in_height; row++) {
        const byte* line = src + (size_t)row * srcPitch;
        byte*       out = dst + (size_t)row * rowBytes;

        if (image->expandCoverage) {
            // coverage without a view swizzle: each R8 byte becomes (255,255,255,R)
            for (x = 0; x < in_width; x++) {
                out[x * 4 + 0] = out[x * 4 + 1] = out[x * 4 + 2] = 255;
                out[x * 4 + 3] = line[x];
            }
        } else {
            Com_Memcpy(out, line, rowBytes);
        }
    }

    vk_upload_touch_image(in_image->texnum);

    region.bufferOffset                    = offset;
    region.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel       = in_mip;
    region.imageSubresource.baseArrayLayer = in_face;
    region.imageSubresource.layerCount     = 1;
    region.imageOffset.x                   = in_x;
    region.imageOffset.y                   = in_y;
    region.imageExtent.width               = in_width;
    region.imageExtent.height              = in_height;
    region.imageExtent.depth               = 1;

    vkCmdCopyBufferToImage(vk_upload_cmd(), staging, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}



/* Block-compressed data, already in the image's format. */
void vk_image_upload_compressed(image_t* in_image, int in_face, int in_mip, int in_x, int in_y, int in_width, int in_height, const void* in_data, int in_size) {
    vkImage_t*        image = &vk_images[in_image->texnum];
    VkBufferImageCopy region = {0};
    VkBuffer          staging;
    VkDeviceSize      offset;
    byte*             dst;

    if (!in_image->texnum || in_size <= 0) {
        return;
    }

    dst = vk_upload_stage(in_size, 16, &staging, &offset);
    Com_Memcpy(dst, in_data, in_size);

    vk_upload_touch_image(in_image->texnum);

    region.bufferOffset                    = offset;
    region.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel       = in_mip;
    region.imageSubresource.baseArrayLayer = in_face;
    region.imageSubresource.layerCount     = 1;
    region.imageOffset.x                   = in_x;
    region.imageOffset.y                   = in_y;
    region.imageExtent.width               = in_width;
    region.imageExtent.height              = in_height;
    region.imageExtent.depth               = 1;

    vkCmdCopyBufferToImage(vk_upload_cmd(), staging, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}



void vk_image_barrier(VkCommandBuffer in_cmd, VkImage in_image, VkImageAspectFlags in_aspect, uint32_t in_mips, uint32_t in_layers, VkImageLayout in_oldLayout, VkImageLayout in_newLayout, VkPipelineStageFlags2 in_srcStage, VkAccessFlags2 in_srcAccess, VkPipelineStageFlags2 in_dstStage, VkAccessFlags2 in_dstAccess) {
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
    barrier.subresourceRange.aspectMask = in_aspect;
    barrier.subresourceRange.levelCount = in_mips;
    barrier.subresourceRange.layerCount = in_layers;

    dep.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers    = &barrier;

    vkCmdPipelineBarrier2(in_cmd, &dep);
}



void vk_memory_barrier(VkCommandBuffer in_cmd, VkPipelineStageFlags2 in_srcStage, VkAccessFlags2 in_srcAccess, VkPipelineStageFlags2 in_dstStage, VkAccessFlags2 in_dstAccess) {
    VkMemoryBarrier2 barrier = {0};
    VkDependencyInfo dep = {0};

    barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    barrier.srcStageMask  = in_srcStage;
    barrier.srcAccessMask = in_srcAccess;
    barrier.dstStageMask  = in_dstStage;
    barrier.dstAccessMask = in_dstAccess;

    dep.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers    = &barrier;

    vkCmdPipelineBarrier2(in_cmd, &dep);
}



/* One mip level of an image changes layout (all layers); stages as vk_image_transition picks them. */
static void vk_mip_barrier(VkCommandBuffer in_cmd, const vkImage_t* in_image, uint32_t in_mip, VkImageLayout in_old, VkImageLayout in_new) {
    VkImageMemoryBarrier2 barrier = {0};
    VkDependencyInfo      dep = {0};

    vk_layout_scope(in_old, &barrier.srcStageMask, &barrier.srcAccessMask);
    vk_layout_scope(in_new, &barrier.dstStageMask, &barrier.dstAccessMask);

    barrier.sType                         = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.oldLayout                     = in_old;
    barrier.newLayout                     = in_new;
    barrier.srcQueueFamilyIndex           = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex           = VK_QUEUE_FAMILY_IGNORED;
    barrier.image                         = in_image->image;
    barrier.subresourceRange.aspectMask   = in_image->aspect;
    barrier.subresourceRange.baseMipLevel = in_mip;
    barrier.subresourceRange.levelCount   = 1;
    barrier.subresourceRange.layerCount   = in_image->layers;

    dep.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers    = &barrier;

    vkCmdPipelineBarrier2(in_cmd, &dep);
}



/*
 * glGenerateMipmap: each level is a linear blit of the one above, every
 * layer at once, recorded into the frame (renderergl2 only asks for it on
 * cubemaps it has just rendered). The image ends in its resting layout.
 */
void vk_image_generate_mips(VkCommandBuffer in_cmd, int in_slot) {
    vkImage_t* image = &vk_images[in_slot];
    uint32_t   mip;
    int        width = image->width, height = image->height;

    if (image->mipLevels < 2) {
        return;
    }

    vk_image_transition(in_cmd, in_slot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_mip_barrier(in_cmd, image, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    for (mip = 1; mip < image->mipLevels; mip++) {
        VkImageBlit blit = {0};
        int         mipWidth = MAX(width >> 1, 1), mipHeight = MAX(height >> 1, 1);

        blit.srcSubresource.aspectMask = image->aspect;
        blit.srcSubresource.mipLevel   = mip - 1;
        blit.srcSubresource.layerCount = image->layers;
        blit.srcOffsets[1].x           = width;
        blit.srcOffsets[1].y           = height;
        blit.srcOffsets[1].z           = 1;
        blit.dstSubresource            = blit.srcSubresource;
        blit.dstSubresource.mipLevel   = mip;
        blit.dstOffsets[1].x           = mipWidth;
        blit.dstOffsets[1].y           = mipHeight;
        blit.dstOffsets[1].z           = 1;
        vkCmdBlitImage(in_cmd, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

        vk_mip_barrier(in_cmd, image, mip, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        width  = mipWidth;
        height = mipHeight;
    }

    // every level is now TRANSFER_SRC; the tracker takes it from there
    image->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vk_image_transition(in_cmd, in_slot, vk_image_resting_layout(image));
}
