#define XR_USE_GRAPHICS_API_VULKAN
#include "vr_vulkan_controller_models.h"

#include "vr_projection_spv.h"
#define CGLTF_IMPLEMENTATION
#include "vendor/cgltf.h"

#include <gdk-pixbuf/gdk-pixbuf.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace nuvio {
namespace {

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

std::string vkError(const char *operation, VkResult result) {
    return std::string(operation) + " VkResult=" + std::to_string(static_cast<int>(result));
}

std::string xrError(XrInstance instance, XrResult result) {
    char text[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, text))) return text;
    return std::to_string(static_cast<int>(result));
}

struct Mat4 { float v[16]{}; };

Mat4 identity() {
    Mat4 m{};
    m.v[0] = m.v[5] = m.v[10] = m.v[15] = 1.0f;
    return m;
}

Mat4 multiply(const Mat4 &a, const Mat4 &b) {
    Mat4 out{};
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            for (int k = 0; k < 4; ++k)
                out.v[column * 4 + row] += a.v[k * 4 + row] * b.v[column * 4 + k];
    return out;
}

Mat4 poseMatrix(const XrPosef &pose) {
    const float x = pose.orientation.x, y = pose.orientation.y;
    const float z = pose.orientation.z, w = pose.orientation.w;
    Mat4 m = identity();
    m.v[0] = 1 - 2 * (y * y + z * z);
    m.v[1] = 2 * (x * y + z * w);
    m.v[2] = 2 * (x * z - y * w);
    m.v[4] = 2 * (x * y - z * w);
    m.v[5] = 1 - 2 * (x * x + z * z);
    m.v[6] = 2 * (y * z + x * w);
    m.v[8] = 2 * (x * z + y * w);
    m.v[9] = 2 * (y * z - x * w);
    m.v[10] = 1 - 2 * (x * x + y * y);
    m.v[12] = pose.position.x;
    m.v[13] = pose.position.y;
    m.v[14] = pose.position.z;
    return m;
}

Mat4 inversePoseMatrix(const XrPosef &pose) {
    XrPosef inverse{};
    inverse.orientation = {-pose.orientation.x, -pose.orientation.y,
                           -pose.orientation.z, pose.orientation.w};
    const Mat4 rotation = poseMatrix(inverse);
    const XrVector3f p = pose.position;
    inverse.position = {
        -(rotation.v[0] * p.x + rotation.v[4] * p.y + rotation.v[8] * p.z),
        -(rotation.v[1] * p.x + rotation.v[5] * p.y + rotation.v[9] * p.z),
        -(rotation.v[2] * p.x + rotation.v[6] * p.y + rotation.v[10] * p.z)};
    return poseMatrix(inverse);
}

Mat4 projectionMatrix(const XrFovf &fov) {
    const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
    const float down = std::tan(fov.angleDown), up = std::tan(fov.angleUp);
    constexpr float nearPlane = 0.03f, farPlane = 50.0f;
    Mat4 m{};
    m.v[0] = 2.0f / (right - left);
    m.v[5] = -2.0f / (up - down);
    m.v[8] = (right + left) / (right - left);
    m.v[9] = -(up + down) / (up - down);
    m.v[10] = farPlane / (nearPlane - farPlane);
    m.v[11] = -1.0f;
    m.v[14] = (farPlane * nearPlane) / (nearPlane - farPlane);
    return m;
}

} // namespace

struct VrVulkanControllerModels::Impl {
    struct Buffer { VkBuffer handle = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; };
    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet descriptor = VK_NULL_HANDLE;
    };
    struct Vertex { float position[3]; float texcoord[2]; };
    struct Primitive {
        Buffer vertices;
        Buffer indices;
        uint32_t indexCount = 0;
        Texture *texture = nullptr;
        std::array<float, 4> baseColor{1, 1, 1, 1};
    };
    struct Model {
        XrRenderModelIdEXT id = XR_NULL_RENDER_MODEL_ID_EXT;
        XrRenderModelEXT handle = XR_NULL_HANDLE;
        XrSpace space = XR_NULL_HANDLE;
        XrPath userPath = XR_NULL_PATH;
        cgltf_data *gltf = nullptr;
        std::vector<uint8_t> asset;
        std::vector<Texture> textures;
        std::unordered_map<const cgltf_texture *, Texture *> textureByAsset;
        std::vector<std::vector<Primitive>> meshes;
        std::vector<XrRenderModelNodeStateEXT> nodeStates;
        std::unordered_map<std::string, size_t> nodeStateIndices;
        XrPosef pose{};
        bool poseValid = false;
        bool poseDiagnosticLogged = false;
        bool poseValidLogged = false;
        bool aimFallbackLogged = false;
        bool nodeStateLogged = false;
        bool staticNodes = false;
    };
    struct Target {
        struct Depth {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
        };
        OpenXrVulkanSwapchain *swapchain = nullptr;
        std::vector<VkImageView> views;
        std::vector<Depth> depths;
        std::vector<VkFramebuffer> framebuffers;
    };

    XrInstance instance = XR_NULL_HANDLE;
    XrSession session = XR_NULL_HANDLE;
    XrSpace baseSpace = XR_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    std::array<XrPath, 2> userPaths{XR_NULL_PATH, XR_NULL_PATH};
    OpenXrVulkanContext *vulkan = nullptr;
    PFN_xrEnumerateInteractionRenderModelIdsEXT enumerateIds = nullptr;
    PFN_xrCreateRenderModelEXT createModel = nullptr;
    PFN_xrDestroyRenderModelEXT destroyModelFunc = nullptr;
    PFN_xrGetRenderModelPropertiesEXT getModelProperties = nullptr;
    PFN_xrCreateRenderModelSpaceEXT createModelSpace = nullptr;
    PFN_xrCreateRenderModelAssetEXT createAsset = nullptr;
    PFN_xrDestroyRenderModelAssetEXT destroyAsset = nullptr;
    PFN_xrGetRenderModelAssetDataEXT getAssetData = nullptr;
    PFN_xrGetRenderModelAssetPropertiesEXT getAssetProperties = nullptr;
    PFN_xrGetRenderModelStateEXT getModelState = nullptr;
    PFN_xrGetRenderModelPoseTopLevelUserPathEXT getModelUserPath = nullptr;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool uploadPool = VK_NULL_HANDLE;
    VkCommandBuffer uploadCommand = VK_NULL_HANDLE;
    VkFence uploadFence = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    std::vector<Target> targets;
    std::vector<Model> models;
    Texture whiteTexture;
    Buffer rayVertices;
    Buffer rayIndices;
    std::array<XrPosef, 2> aimPoses{};
    std::array<bool, 2> aimTracked{};
    std::array<float, 2> rayDistances{3.5f, 3.5f};
    std::array<bool, 2> rayPressed{};
    bool supported = false;
    bool dirty = true;
    std::chrono::steady_clock::time_point nextEnumeration{};
    std::function<void(const std::string &)> logger;

    void log(const std::string &message) const { if (logger) logger(message); }
    bool load(const char *name, PFN_xrVoidFunction *out) {
        return XR_SUCCEEDED(xrGetInstanceProcAddr(instance, name, out)) && *out;
    }
    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                      const void *data, Buffer *out, std::string *error);
    bool createTexture(const uint8_t *rgba, uint32_t width, uint32_t height,
                       Texture *out, std::string *error);
    bool createTextureFromView(const cgltf_texture_view *view, Model &model,
                               Texture **out, std::string *error);
    bool createModelAsset(XrRenderModelIdEXT id, Model *out, std::string *error);
    bool compileMeshes(Model &model, std::string *error);
    bool createPipeline(std::string *error);
    bool createTargets(const std::vector<OpenXrVulkanSwapchain *> &swapchains,
                       std::string *error);
    void update(XrTime time, bool changed, const std::array<XrPosef, 2> &poses,
                const std::array<bool, 2> &tracked,
                const std::array<float, 2> &distances,
                const std::array<bool, 2> &pressed);
    void enumerateModels();
    void updateModel(Model &model, XrTime time);
    bool hasVisibleModels() const;
    bool drawNode(VkCommandBuffer command, const Model &model, const cgltf_node *node,
                  const Mat4 &parent, const Mat4 &viewProjection,
                  std::string *error) const;
    bool record(VkCommandBuffer command, uint32_t eye, uint32_t imageIndex,
                const XrView &view, std::string *error) const;
    void destroyRuntimeModel(Model &model);
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags required) const;
    bool submitUpload(std::string *error);
};

uint32_t VrVulkanControllerModels::Impl::memoryType(
    uint32_t bits, VkMemoryPropertyFlags required) const {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) &&
            (properties.memoryTypes[i].propertyFlags & required) == required) return i;
    return UINT32_MAX;
}

bool VrVulkanControllerModels::Impl::createBuffer(
    VkDeviceSize size, VkBufferUsageFlags usage, const void *data,
    Buffer *out, std::string *error) {
    if (!out || size == 0) return fail(error, "controller model buffer has an empty allocation");
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkCreateBuffer(device, &info, nullptr, &out->handle);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateBuffer(controller)", result));
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, out->handle, &requirements);
    uint32_t type = memoryType(requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) {
        vkDestroyBuffer(device, out->handle, nullptr);
        out->handle = VK_NULL_HANDLE;
        return fail(error, "controller model buffer has no coherent host-visible memory type");
    }
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    result = vkAllocateMemory(device, &allocation, nullptr, &out->memory);
    if (result == VK_SUCCESS) result = vkBindBufferMemory(device, out->handle, out->memory, 0);
    if (result != VK_SUCCESS) {
        if (out->memory) vkFreeMemory(device, out->memory, nullptr);
        vkDestroyBuffer(device, out->handle, nullptr);
        *out = {};
        return fail(error, vkError("allocate controller model buffer", result));
    }
    if (data) {
        void *mapped = nullptr;
        result = vkMapMemory(device, out->memory, 0, size, 0, &mapped);
        if (result == VK_SUCCESS) {
            std::memcpy(mapped, data, static_cast<size_t>(size));
            vkUnmapMemory(device, out->memory);
        }
        if (result != VK_SUCCESS) {
            vkDestroyBuffer(device, out->handle, nullptr);
            vkFreeMemory(device, out->memory, nullptr);
            *out = {};
            return fail(error, vkError("map controller model buffer", result));
        }
    }
    return true;
}

bool VrVulkanControllerModels::Impl::submitUpload(std::string *error) {
    VkResult result = vkResetFences(device, 1, &uploadFence);
    if (result != VK_SUCCESS) return fail(error, vkError("reset model upload fence", result));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &uploadCommand;
    {
        std::lock_guard<std::mutex> lock(vulkan->queueMutex());
        result = vkQueueSubmit(queue, 1, &submit, uploadFence);
    }
    if (result == VK_SUCCESS) result = vkWaitForFences(device, 1, &uploadFence, VK_TRUE, 2'000'000'000ull);
    return result == VK_SUCCESS || fail(error, vkError("upload runtime controller texture", result));
}

bool VrVulkanControllerModels::Impl::createTexture(
    const uint8_t *rgba, uint32_t width, uint32_t height,
    Texture *out, std::string *error) {
    if (!rgba || !width || !height || !out) return fail(error, "invalid controller texture source");
    Buffer staging;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    if (!createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, rgba, &staging, error)) return false;
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkCreateImage(device, &imageInfo, nullptr, &out->image);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, staging.handle, nullptr);
        vkFreeMemory(device, staging.memory, nullptr);
        return fail(error, vkError("create runtime controller texture", result));
    }
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, out->image, &requirements);
    uint32_t type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) type = memoryType(requirements.memoryTypeBits, 0);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    result = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT
        : vkAllocateMemory(device, &allocation, nullptr, &out->memory);
    if (result == VK_SUCCESS) result = vkBindImageMemory(device, out->image, out->memory, 0);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, staging.handle, nullptr);
        vkFreeMemory(device, staging.memory, nullptr);
        vkDestroyImage(device, out->image, nullptr);
        *out = {};
        return fail(error, vkError("allocate runtime controller texture", result));
    }
    vkResetCommandBuffer(uploadCommand, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(uploadCommand, &begin);
    VkImageMemoryBarrier toTransfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = out->image;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (result == VK_SUCCESS) vkCmdPipelineBarrier(uploadCommand,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
        0, nullptr, 0, nullptr, 1, &toTransfer);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    if (result == VK_SUCCESS) vkCmdCopyBufferToImage(uploadCommand, staging.handle, out->image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    VkImageMemoryBarrier toSample{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toSample.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toSample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toSample.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toSample.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toSample.srcQueueFamilyIndex = toSample.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toSample.image = out->image;
    toSample.subresourceRange = toTransfer.subresourceRange;
    if (result == VK_SUCCESS) vkCmdPipelineBarrier(uploadCommand,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
        0, nullptr, 0, nullptr, 1, &toSample);
    if (result == VK_SUCCESS) result = vkEndCommandBuffer(uploadCommand);
    if (result == VK_SUCCESS) result = submitUpload(error) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    vkDestroyBuffer(device, staging.handle, nullptr);
    vkFreeMemory(device, staging.memory, nullptr);
    if (result != VK_SUCCESS) {
        vkDestroyImage(device, out->image, nullptr);
        vkFreeMemory(device, out->memory, nullptr);
        *out = {};
        if (error && error->empty()) *error = vkError("upload controller texture", result);
        return false;
    }
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = out->image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    result = vkCreateImageView(device, &viewInfo, nullptr, &out->view);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller texture view", result));
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = descriptorPool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &descriptorLayout;
    result = vkAllocateDescriptorSets(device, &allocate, &out->descriptor);
    if (result != VK_SUCCESS) return fail(error, vkError("allocate controller texture descriptor", result));
    VkDescriptorImageInfo imageDescriptor{sampler, out->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = out->descriptor;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imageDescriptor;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    return true;
}

bool VrVulkanControllerModels::Impl::createTextureFromView(
    const cgltf_texture_view *textureView, Model &model,
    Texture **out, std::string *error) {
    *out = &whiteTexture;
    if (!textureView || !textureView->texture || !textureView->texture->image) return true;
    const auto existing = model.textureByAsset.find(textureView->texture);
    if (existing != model.textureByAsset.end()) {
        *out = existing->second;
        return true;
    }
    const cgltf_image *image = textureView->texture->image;
    const uint8_t *encoded = image->buffer_view ? cgltf_buffer_view_data(image->buffer_view) : nullptr;
    const size_t encodedSize = image->buffer_view ? image->buffer_view->size : 0;
    if (!encoded || !encodedSize) return true;
    GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
    if (!loader) return fail(error, "could not create controller texture decoder");
    GError *decodeError = nullptr;
    const gboolean wrote = gdk_pixbuf_loader_write(loader, encoded, encodedSize, &decodeError);
    const gboolean closed = wrote && gdk_pixbuf_loader_close(loader, &decodeError);
    GdkPixbuf *pixbuf = closed ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;
    if (!pixbuf) {
        const std::string reason = decodeError ? decodeError->message : "unsupported image format";
        if (decodeError) g_error_free(decodeError);
        g_object_unref(loader);
        log("event=VULKAN_CONTROLLER_TEXTURE_DECODE_FAILED reason=" + reason);
        return true;
    }
    const int width = gdk_pixbuf_get_width(pixbuf), height = gdk_pixbuf_get_height(pixbuf);
    const int channels = gdk_pixbuf_get_n_channels(pixbuf), stride = gdk_pixbuf_get_rowstride(pixbuf);
    const guchar *pixels = gdk_pixbuf_get_pixels(pixbuf);
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || channels < 3) {
        g_object_unref(loader);
        return fail(error, "SteamVR controller texture dimensions/format are invalid");
    }
    std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        const guchar *row = pixels + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x) {
            const size_t src = static_cast<size_t>(x) * channels;
            const size_t dst = (static_cast<size_t>(y) * width + x) * 4;
            rgba[dst] = row[src]; rgba[dst + 1] = row[src + 1];
            rgba[dst + 2] = row[src + 2]; rgba[dst + 3] = channels == 4 ? row[src + 3] : 255;
        }
    }
    g_object_unref(loader);
    model.textures.emplace_back();
    Texture *texture = &model.textures.back();
    if (!createTexture(rgba.data(), static_cast<uint32_t>(width),
                       static_cast<uint32_t>(height), texture, error)) return false;
    model.textureByAsset[textureView->texture] = texture;
    *out = texture;
    return true;
}

bool VrVulkanControllerModels::Impl::createPipeline(std::string *error) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    VkResult result = vkCreateSampler(device, &samplerInfo, nullptr, &sampler);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller sampler", result));

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo descriptorInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptorInfo.bindingCount = 1;
    descriptorInfo.pBindings = &binding;
    result = vkCreateDescriptorSetLayout(device, &descriptorInfo, nullptr, &descriptorLayout);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller descriptor layout", result));
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 256;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    result = vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller descriptor pool", result));

    for (VkFormat candidate : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice, candidate, &properties);
        if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            depthFormat = candidate;
            break;
        }
    }
    if (depthFormat == VK_FORMAT_UNDEFINED)
        return fail(error, "no controller depth attachment format");
    VkAttachmentDescription attachment{};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription depth{};
    depth.format = depthFormat;
    depth.samples = VK_SAMPLE_COUNT_1_BIT;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const VkAttachmentDescription attachments[] = {attachment, depth};
    VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color;
    subpass.pDepthStencilAttachment = &depthRef;
    const VkSubpassDependency dependency{
        VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
        0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0};
    VkRenderPassCreateInfo renderInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    renderInfo.attachmentCount = 2;
    renderInfo.pAttachments = attachments;
    renderInfo.subpassCount = 1;
    renderInfo.pSubpasses = &subpass;
    renderInfo.dependencyCount = 1;
    renderInfo.pDependencies = &dependency;
    result = vkCreateRenderPass(device, &renderInfo, nullptr, &renderPass);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller render pass", result));

    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    push.size = 80;
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &descriptorLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &push;
    result = vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller pipeline layout", result));

    auto makeShader = [&](const uint32_t *code, size_t size, VkShaderModule *module) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = size;
        info.pCode = code;
        return vkCreateShaderModule(device, &info, nullptr, module);
    };
    VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
    result = makeShader(kVrControllerVertSpv, kVrControllerVertSpvSize, &vertex);
    if (result == VK_SUCCESS)
        result = makeShader(kVrControllerFragSpv, kVrControllerFragSpvSize, &fragment);
    if (result != VK_SUCCESS) {
        if (vertex) vkDestroyShaderModule(device, vertex, nullptr);
        return fail(error, vkError("create controller shader module", result));
    }
    const VkPipelineShaderStageCreateInfo stages[] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
         VK_SHADER_STAGE_VERTEX_BIT, vertex, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
         VK_SHADER_STAGE_FRAGMENT_BIT, fragment, "main", nullptr},
    };
    VkVertexInputBindingDescription vertexBinding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, texcoord)},
    };
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &vertexBinding;
    vertexInput.vertexAttributeDescriptionCount = 2;
    vertexInput.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depthState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthState.depthTestEnable = VK_TRUE;
    depthState.depthWriteEnable = VK_TRUE;
    depthState.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.blendEnable = VK_TRUE;
    blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;
    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamicStates;
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewport;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pDepthStencilState = &depthState;
    pipelineInfo.pColorBlendState = &blend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = renderPass;
    result = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    vkDestroyShaderModule(device, fragment, nullptr);
    vkDestroyShaderModule(device, vertex, nullptr);
    if (result != VK_SUCCESS) return fail(error, vkError("create controller graphics pipeline", result));

    VkCommandPoolCreateInfo uploadPoolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    uploadPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    uploadPoolInfo.queueFamilyIndex = queueFamily;
    result = vkCreateCommandPool(device, &uploadPoolInfo, nullptr, &uploadPool);
    if (result != VK_SUCCESS) return fail(error, vkError("create model upload pool", result));
    VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commandInfo.commandPool = uploadPool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    result = vkAllocateCommandBuffers(device, &commandInfo, &uploadCommand);
    if (result != VK_SUCCESS) return fail(error, vkError("allocate model upload command", result));
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    result = vkCreateFence(device, &fenceInfo, nullptr, &uploadFence);
    if (result != VK_SUCCESS) return fail(error, vkError("create model upload fence", result));
    return true;
}

bool VrVulkanControllerModels::Impl::createTargets(
    const std::vector<OpenXrVulkanSwapchain *> &swapchains, std::string *error) {
    targets.reserve(swapchains.size());
    for (auto *swapchain : swapchains) {
        if (!swapchain || swapchain->format() != format || !swapchain->imageCount())
            return fail(error, "invalid OpenXR swapchain for SteamVR controller layer");
        targets.emplace_back();
        Target &target = targets.back();
        target.swapchain = swapchain;
        target.views.reserve(swapchain->imageCount());
        target.depths.reserve(swapchain->imageCount());
        target.framebuffers.reserve(swapchain->imageCount());
        for (uint32_t index = 0; index < swapchain->imageCount(); ++index) {
            VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            viewInfo.image = swapchain->image(index);
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = swapchain->format();
            viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            VkResult result = vkCreateImageView(device, &viewInfo, nullptr, &view);
            if (result != VK_SUCCESS) return fail(error, vkError("create controller layer image view", result));
            target.views.push_back(view);
            target.depths.emplace_back();
            auto &depth = target.depths.back();
            VkImageCreateInfo depthInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            depthInfo.imageType = VK_IMAGE_TYPE_2D;
            depthInfo.format = depthFormat;
            depthInfo.extent = {swapchain->width(), swapchain->height(), 1};
            depthInfo.mipLevels = 1;
            depthInfo.arrayLayers = 1;
            depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            result = vkCreateImage(device, &depthInfo, nullptr, &depth.image);
            if (result != VK_SUCCESS) return fail(error, vkError("create controller depth image", result));
            VkMemoryRequirements requirements{};
            vkGetImageMemoryRequirements(device, depth.image, &requirements);
            uint32_t type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == UINT32_MAX) type = memoryType(requirements.memoryTypeBits, 0);
            if (type == UINT32_MAX) return fail(error, "no controller depth memory type");
            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocation.allocationSize = requirements.size;
            allocation.memoryTypeIndex = type;
            result = vkAllocateMemory(device, &allocation, nullptr, &depth.memory);
            if (result == VK_SUCCESS) result = vkBindImageMemory(device, depth.image, depth.memory, 0);
            if (result != VK_SUCCESS) return fail(error, vkError("allocate controller depth memory", result));
            VkImageViewCreateInfo depthView{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            depthView.image = depth.image;
            depthView.viewType = VK_IMAGE_VIEW_TYPE_2D;
            depthView.format = depthFormat;
            depthView.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            result = vkCreateImageView(device, &depthView, nullptr, &depth.view);
            if (result != VK_SUCCESS) return fail(error, vkError("create controller depth view", result));
            const VkImageView attachments[] = {view, depth.view};
            VkFramebufferCreateInfo framebufferInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            framebufferInfo.renderPass = renderPass;
            framebufferInfo.attachmentCount = 2;
            framebufferInfo.pAttachments = attachments;
            framebufferInfo.width = swapchain->width();
            framebufferInfo.height = swapchain->height();
            framebufferInfo.layers = 1;
            VkFramebuffer framebuffer = VK_NULL_HANDLE;
            result = vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer);
            if (result != VK_SUCCESS) return fail(error, vkError("create controller layer framebuffer", result));
            target.framebuffers.push_back(framebuffer);
        }
    }
    return true;
}

bool VrVulkanControllerModels::Impl::compileMeshes(Model &model, std::string *error) {
    if (!model.gltf) return false;
    model.meshes.resize(model.gltf->meshes_count);
    model.textures.reserve(model.gltf->textures_count);
    for (cgltf_size meshIndex = 0; meshIndex < model.gltf->meshes_count; ++meshIndex) {
        const cgltf_mesh &mesh = model.gltf->meshes[meshIndex];
        for (cgltf_size primitiveIndex = 0; primitiveIndex < mesh.primitives_count; ++primitiveIndex) {
            const cgltf_primitive &source = mesh.primitives[primitiveIndex];
            if (source.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor *positions = cgltf_find_accessor(
                &source, cgltf_attribute_type_position, 0);
            if (!positions || positions->count == 0 || positions->count > 2'000'000) continue;
            const cgltf_accessor *texcoords = cgltf_find_accessor(
                &source, cgltf_attribute_type_texcoord, 0);
            std::vector<Vertex> vertices(positions->count);
            bool valid = true;
            for (cgltf_size vertex = 0; vertex < positions->count; ++vertex) {
                cgltf_float value[4]{};
                if (!cgltf_accessor_read_float(positions, vertex, value, 3)) { valid = false; break; }
                std::copy_n(value, 3, vertices[vertex].position);
                if (texcoords && cgltf_accessor_read_float(texcoords, vertex, value, 2)) {
                    vertices[vertex].texcoord[0] = value[0];
                    vertices[vertex].texcoord[1] = value[1];
                } else {
                    vertices[vertex].texcoord[0] = vertices[vertex].texcoord[1] = 0.0f;
                }
            }
            if (!valid) continue;
            std::vector<uint32_t> sourceIndices;
            const cgltf_size sourceIndexCount = source.indices ? source.indices->count : positions->count;
            if (sourceIndexCount > 6'000'000) continue;
            sourceIndices.reserve(sourceIndexCount);
            for (cgltf_size i = 0; i < sourceIndexCount; ++i) {
                const cgltf_size index = source.indices ? cgltf_accessor_read_index(source.indices, i) : i;
                if (index >= positions->count) { valid = false; break; }
                sourceIndices.push_back(static_cast<uint32_t>(index));
            }
            if (!valid) continue;
            Primitive draw;
            const cgltf_material *material = source.material;
            const cgltf_texture_view *baseTexture = nullptr;
            if (material && material->has_pbr_metallic_roughness) {
                std::copy_n(material->pbr_metallic_roughness.base_color_factor, 4,
                            draw.baseColor.begin());
                baseTexture = &material->pbr_metallic_roughness.base_color_texture;
            }
            if (baseTexture && baseTexture->texture && texcoords && baseTexture->has_transform) {
                const auto &transform = baseTexture->transform;
                for (auto &vertex : vertices) {
                    const float u = vertex.texcoord[0] * transform.scale[0];
                    const float v = vertex.texcoord[1] * transform.scale[1];
                    const float c = std::cos(transform.rotation), s = std::sin(transform.rotation);
                    vertex.texcoord[0] = transform.offset[0] + c * u - s * v;
                    vertex.texcoord[1] = transform.offset[1] + s * u + c * v;
                }
            }
            std::vector<uint32_t> indices;
            switch (source.type) {
                case cgltf_primitive_type_triangles:
                    indices = std::move(sourceIndices);
                    break;
                default:
                    continue;
            }
            if (indices.size() < 3) continue;
            if (baseTexture && baseTexture->texture &&
                !createTextureFromView(baseTexture, model, &draw.texture, error)) return false;
            if (!draw.texture) draw.texture = &whiteTexture;
            if (!createBuffer(vertices.size() * sizeof(Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                              vertices.data(), &draw.vertices, error) ||
                !createBuffer(indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                              indices.data(), &draw.indices, error)) return false;
            draw.indexCount = static_cast<uint32_t>(indices.size());
            model.meshes[meshIndex].push_back(std::move(draw));
        }
    }
    return std::any_of(model.meshes.begin(), model.meshes.end(),
        [](const auto &mesh) { return !mesh.empty(); });
}

bool VrVulkanControllerModels::Impl::createModelAsset(
    XrRenderModelIdEXT id, Model *out, std::string *error) {
    if (!out) return false;
    log("event=VULKAN_CONTROLLER_ASSET stage=create-model id=" + std::to_string(id));
    Model &model = *out;
    model.id = id;
    XrRenderModelCreateInfoEXT modelInfo{XR_TYPE_RENDER_MODEL_CREATE_INFO_EXT};
    modelInfo.renderModelId = id;
    // Interaction render models are guaranteed to be available without
    // required glTF extensions. Do not make model loading depend on optional
    // extension negotiation with the runtime.
    modelInfo.gltfExtensionCount = 0;
    modelInfo.gltfExtensions = nullptr;
    XrResult result = createModel(session, &modelInfo, &model.handle);
    if (XR_FAILED(result)) return fail(error, "xrCreateRenderModelEXT: " + xrError(instance, result));
    XrRenderModelSpaceCreateInfoEXT spaceInfo{XR_TYPE_RENDER_MODEL_SPACE_CREATE_INFO_EXT};
    spaceInfo.renderModel = model.handle;
    result = createModelSpace(session, &spaceInfo, &model.space);
    if (XR_FAILED(result)) return fail(error, "xrCreateRenderModelSpaceEXT: " + xrError(instance, result));
    log("event=VULKAN_CONTROLLER_ASSET stage=properties id=" + std::to_string(id));
    XrInteractionRenderModelTopLevelUserPathGetInfoEXT pathInfo{
        XR_TYPE_INTERACTION_RENDER_MODEL_TOP_LEVEL_USER_PATH_GET_INFO_EXT};
    pathInfo.topLevelUserPathCount = static_cast<uint32_t>(userPaths.size());
    pathInfo.topLevelUserPaths = userPaths.data();
    const XrResult pathResult = getModelUserPath(model.handle, &pathInfo, &model.userPath);
    log("event=VULKAN_CONTROLLER_USER_PATH id=" + std::to_string(id) +
        " result=" + xrError(instance, pathResult) +
        " hand=" + (model.userPath == userPaths[0] ? "left" :
                     model.userPath == userPaths[1] ? "right" : "unknown"));

    XrRenderModelPropertiesGetInfoEXT propertiesInfo{XR_TYPE_RENDER_MODEL_PROPERTIES_GET_INFO_EXT};
    XrRenderModelPropertiesEXT properties{XR_TYPE_RENDER_MODEL_PROPERTIES_EXT};
    result = getModelProperties(model.handle, &propertiesInfo, &properties);
    if (XR_FAILED(result)) return fail(error, "xrGetRenderModelPropertiesEXT: " + xrError(instance, result));
    if (properties.animatableNodeCount > 4096)
        return fail(error, "SteamVR controller has too many animated nodes");
    log("event=VULKAN_CONTROLLER_ASSET stage=download id=" + std::to_string(id));
    XrRenderModelAssetCreateInfoEXT assetInfo{XR_TYPE_RENDER_MODEL_ASSET_CREATE_INFO_EXT};
    assetInfo.cacheId = properties.cacheId;
    XrRenderModelAssetEXT assetHandle = XR_NULL_HANDLE;
    result = createAsset(session, &assetInfo, &assetHandle);
    if (XR_FAILED(result)) return fail(error, "xrCreateRenderModelAssetEXT: " + xrError(instance, result));
    XrRenderModelAssetDataGetInfoEXT dataInfo{XR_TYPE_RENDER_MODEL_ASSET_DATA_GET_INFO_EXT};
    XrRenderModelAssetDataEXT data{XR_TYPE_RENDER_MODEL_ASSET_DATA_EXT};
    result = getAssetData(assetHandle, &dataInfo, &data);
    if ((XR_SUCCEEDED(result) || result == XR_ERROR_SIZE_INSUFFICIENT) && data.bufferCountOutput) {
        if (data.bufferCountOutput > 64u * 1024u * 1024u) {
            destroyAsset(assetHandle);
            return fail(error, "SteamVR controller GLB exceeds 64 MiB");
        }
        model.asset.resize(data.bufferCountOutput);
        data.bufferCapacityInput = static_cast<uint32_t>(model.asset.size());
        data.buffer = model.asset.data();
        data.bufferCountOutput = 0;
        result = getAssetData(assetHandle, &dataInfo, &data);
        if (XR_SUCCEEDED(result) && data.bufferCountOutput <= model.asset.size())
            model.asset.resize(data.bufferCountOutput);
        else if (XR_SUCCEEDED(result)) result = XR_ERROR_SIZE_INSUFFICIENT;
    }
    if (XR_SUCCEEDED(result) && properties.animatableNodeCount) {
        std::vector<XrRenderModelAssetNodePropertiesEXT> nodeProperties(properties.animatableNodeCount);
        XrRenderModelAssetPropertiesGetInfoEXT nodeInfo{XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_GET_INFO_EXT};
        XrRenderModelAssetPropertiesEXT assetProperties{XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_EXT};
        assetProperties.nodePropertyCount = static_cast<uint32_t>(nodeProperties.size());
        assetProperties.nodeProperties = nodeProperties.data();
        result = getAssetProperties(assetHandle, &nodeInfo, &assetProperties);
        if (XR_SUCCEEDED(result)) {
            model.nodeStates.resize(nodeProperties.size());
            for (size_t i = 0; i < nodeProperties.size(); ++i)
                model.nodeStateIndices.emplace(nodeProperties[i].uniqueName, i);
        }
    }
    destroyAsset(assetHandle);
    if (XR_FAILED(result)) return fail(error, "read SteamVR controller GLB asset: " + xrError(instance, result));
    log("event=VULKAN_CONTROLLER_ASSET stage=parse id=" + std::to_string(id) +
        " bytes=" + std::to_string(model.asset.size()));
    cgltf_options options{};
    if (model.asset.empty() || cgltf_parse(&options, model.asset.data(), model.asset.size(), &model.gltf) != cgltf_result_success ||
        cgltf_load_buffers(&options, model.gltf, nullptr) != cgltf_result_success)
        return fail(error, "parse SteamVR controller GLB asset");
    log("event=VULKAN_CONTROLLER_ASSET stage=meshes id=" + std::to_string(id));
    if (!compileMeshes(model, error)) return fail(error, "SteamVR controller GLB has no supported triangle meshes");
    log("event=VULKAN_RUNTIME_CONTROLLER_MODEL_READY id=" + std::to_string(id) +
        " primitives=" + std::to_string(model.meshes.size()) +
        " animated-nodes=" + std::to_string(model.nodeStates.size()));
    return true;
}

void VrVulkanControllerModels::Impl::destroyRuntimeModel(Model &model) {
    for (auto &mesh : model.meshes) {
        for (auto &primitive : mesh) {
            if (primitive.vertices.handle) vkDestroyBuffer(device, primitive.vertices.handle, nullptr);
            if (primitive.vertices.memory) vkFreeMemory(device, primitive.vertices.memory, nullptr);
            if (primitive.indices.handle) vkDestroyBuffer(device, primitive.indices.handle, nullptr);
            if (primitive.indices.memory) vkFreeMemory(device, primitive.indices.memory, nullptr);
        }
    }
    for (auto &texture : model.textures) {
        if (texture.descriptor) vkFreeDescriptorSets(device, descriptorPool, 1, &texture.descriptor);
        if (texture.view) vkDestroyImageView(device, texture.view, nullptr);
        if (texture.image) vkDestroyImage(device, texture.image, nullptr);
        if (texture.memory) vkFreeMemory(device, texture.memory, nullptr);
    }
    model.meshes.clear();
    model.textures.clear();
    if (model.gltf) cgltf_free(model.gltf);
    model.gltf = nullptr;
    model.asset.clear();
    if (model.space) xrDestroySpace(model.space);
    model.space = XR_NULL_HANDLE;
    if (model.handle && destroyModelFunc) destroyModelFunc(model.handle);
    model.handle = XR_NULL_HANDLE;
    model.poseValid = false;
}

void VrVulkanControllerModels::Impl::enumerateModels() {
    if (!enumerateIds) return;
    log("event=VULKAN_CONTROLLER_ENUM stage=query");
    XrInteractionRenderModelIdsEnumerateInfoEXT enumerateInfo{
        XR_TYPE_INTERACTION_RENDER_MODEL_IDS_ENUMERATE_INFO_EXT};
    uint32_t count = 0;
    XrResult result = enumerateIds(session, &enumerateInfo, 0, &count, nullptr);
    if (XR_FAILED(result)) {
        log("event=VULKAN_CONTROLLER_MODEL_ENUMERATION_FAILED reason=" + xrError(instance, result));
        return;
    }
    if (count > 64) {
        log("event=VULKAN_CONTROLLER_MODEL_ENUMERATION_FAILED reason=too-many-models count=" +
            std::to_string(count));
        return;
    }
    log("event=VULKAN_CONTROLLER_ENUM stage=list count=" + std::to_string(count));
    std::vector<XrRenderModelIdEXT> ids(count);
    if (count) {
        result = enumerateIds(session, &enumerateInfo, count, &count, ids.data());
        if (XR_FAILED(result)) {
            log("event=VULKAN_CONTROLLER_MODEL_LIST_FAILED reason=" + xrError(instance, result));
            return;
        }
        ids.resize(count);
    }
    for (auto it = models.begin(); it != models.end();) {
        if (std::find(ids.begin(), ids.end(), it->id) == ids.end()) {
            destroyRuntimeModel(*it);
            it = models.erase(it);
        } else ++it;
    }
    for (const auto id : ids) {
        if (std::any_of(models.begin(), models.end(), [id](const Model &model) { return model.id == id; }))
            continue;
        Model model;
        std::string error;
        log("event=VULKAN_CONTROLLER_ENUM stage=load id=" + std::to_string(id));
        if (createModelAsset(id, &model, &error)) models.push_back(std::move(model));
        else {
            destroyRuntimeModel(model);
            log("event=VULKAN_CONTROLLER_MODEL_LOAD_FAILED id=" + std::to_string(id) +
                " reason=" + error);
        }
    }
    log("event=VULKAN_CONTROLLER_MODEL_COUNT count=" + std::to_string(models.size()));
}

void VrVulkanControllerModels::Impl::updateModel(Model &model, XrTime time) {
    model.poseValid = false;
    if (!model.nodeStates.empty()) {
        XrRenderModelStateGetInfoEXT stateInfo{XR_TYPE_RENDER_MODEL_STATE_GET_INFO_EXT};
        stateInfo.displayTime = time;
        XrRenderModelStateEXT state{XR_TYPE_RENDER_MODEL_STATE_EXT};
        state.nodeStateCount = static_cast<uint32_t>(model.nodeStates.size());
        state.nodeStates = model.nodeStates.data();
        const XrResult stateResult = getModelState(model.handle, &stateInfo, &state);
        if (XR_FAILED(stateResult)) {
            log("event=VULKAN_CONTROLLER_MODEL_STATE_FAILED id=" + std::to_string(model.id) +
                " reason=" + xrError(instance, stateResult));
            return;
        }
        const size_t visibleCount = std::count_if(model.nodeStates.begin(), model.nodeStates.end(),
            [](const XrRenderModelNodeStateEXT &node) { return node.isVisible == XR_TRUE; });
        model.staticNodes = visibleCount == 0;
        if (!model.nodeStateLogged) {
            log("event=VULKAN_CONTROLLER_NODE_STATE id=" + std::to_string(model.id) +
                " visible=" + std::to_string(visibleCount) +
                " total=" + std::to_string(model.nodeStates.size()) +
                " static-fallback=" + (model.staticNodes ? "yes" : "no"));
            model.nodeStateLogged = true;
        }
    }
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    const XrResult result = xrLocateSpace(model.space, baseSpace, time, &location);
    const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                       XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_FAILED(result) || (location.locationFlags & valid) != valid) {
        if (!model.poseDiagnosticLogged) {
            log("event=VULKAN_CONTROLLER_MODEL_POSE_INVALID id=" + std::to_string(model.id) +
                " result=" + xrError(instance, result) +
                " flags=" + std::to_string(location.locationFlags));
            model.poseDiagnosticLogged = true;
        }
        // Some runtimes expose the render-model asset before its model space
        // tracks. Keep the runtime mesh visible using the active hand aim pose.
        for (size_t hand = 0; hand < userPaths.size(); ++hand) {
            if (model.userPath == userPaths[hand] && aimTracked[hand]) {
                model.pose = aimPoses[hand];
                model.poseValid = true;
                if (!model.aimFallbackLogged) {
                    log("event=VULKAN_CONTROLLER_MODEL_AIM_FALLBACK id=" +
                        std::to_string(model.id) + " hand=" + std::to_string(hand));
                    model.aimFallbackLogged = true;
                }
                return;
            }
        }
        return;
    }
    if (model.poseDiagnosticLogged) {
        log("event=VULKAN_CONTROLLER_MODEL_POSE_RECOVERED id=" + std::to_string(model.id));
        model.poseDiagnosticLogged = false;
    }
    model.pose = location.pose;
    model.poseValid = true;
    model.aimFallbackLogged = false;
    if (!model.poseValidLogged) {
        log("event=VULKAN_CONTROLLER_MODEL_POSE_VALID id=" + std::to_string(model.id) +
            " position=" + std::to_string(model.pose.position.x) + "," +
            std::to_string(model.pose.position.y) + "," +
            std::to_string(model.pose.position.z));
        model.poseValidLogged = true;
    }
}

void VrVulkanControllerModels::Impl::update(XrTime time, bool changed,
    const std::array<XrPosef, 2> &poses, const std::array<bool, 2> &tracked,
    const std::array<float, 2> &distances, const std::array<bool, 2> &pressed) {
    aimPoses = poses;
    aimTracked = tracked;
    rayDistances = distances;
    rayPressed = pressed;
    if (changed) dirty = true;
    const auto now = std::chrono::steady_clock::now();
    if (dirty || (models.empty() && now >= nextEnumeration)) {
        enumerateModels();
        dirty = false;
        nextEnumeration = now + std::chrono::seconds(5);
    }
    for (auto &model : models) updateModel(model, time);
}

bool VrVulkanControllerModels::Impl::hasVisibleModels() const {
    if (std::any_of(aimTracked.begin(), aimTracked.end(), [](bool tracked) { return tracked; }))
        return true;
    return std::any_of(models.begin(), models.end(),
        [](const Model &model) { return model.poseValid; });
}

bool VrVulkanControllerModels::Impl::drawNode(
    VkCommandBuffer command, const Model &model, const cgltf_node *node,
    const Mat4 &parent, const Mat4 &viewProjection, std::string *error) const {
    if (!node) return true;
    Mat4 local{};
    const XrRenderModelNodeStateEXT *state = nullptr;
    bool visible = true;
    if (!model.staticNodes && node->name) {
        const auto found = model.nodeStateIndices.find(node->name);
        if (found != model.nodeStateIndices.end() && found->second < model.nodeStates.size()) {
            state = &model.nodeStates[found->second];
            visible = state->isVisible == XR_TRUE;
        }
    }
    if (node->name && std::strcmp(node->name, "body") == 0) {
        state = nullptr;
        visible = true;
    }
    if (!visible) return true;
    if (state) local = poseMatrix(state->nodePose);
    else cgltf_node_transform_local(node, local.v);
    const Mat4 world = multiply(parent, local);
    if (node->mesh && model.gltf) {
        const ptrdiff_t meshIndex = node->mesh - model.gltf->meshes;
        if (meshIndex >= 0 && static_cast<size_t>(meshIndex) < model.meshes.size()) {
            for (const auto &primitive : model.meshes[static_cast<size_t>(meshIndex)]) {
                if (!primitive.vertices.handle || !primitive.indices.handle || !primitive.texture) continue;
                struct Push { Mat4 mvp; std::array<float, 4> color; } push{
                    multiply(viewProjection, world), primitive.baseColor};
                vkCmdPushConstants(command, pipelineLayout,
                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                    0, sizeof(push), &push);
                const VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(command, 0, 1, &primitive.vertices.handle, &offset);
                vkCmdBindIndexBuffer(command, primitive.indices.handle, 0, VK_INDEX_TYPE_UINT32);
                const VkDescriptorSet descriptor = primitive.texture->descriptor
                    ? primitive.texture->descriptor : whiteTexture.descriptor;
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    pipelineLayout, 0, 1, &descriptor, 0, nullptr);
                vkCmdDrawIndexed(command, primitive.indexCount, 1, 0, 0, 0);
            }
        }
    }
    for (cgltf_size child = 0; child < node->children_count; ++child)
        if (!drawNode(command, model, node->children[child], world, viewProjection, error)) return false;
    return true;
}

bool VrVulkanControllerModels::Impl::record(
    VkCommandBuffer command, uint32_t eye, uint32_t imageIndex,
    const XrView &view, std::string *error) const {
    if (eye >= targets.size() || imageIndex >= targets[eye].framebuffers.size())
        return fail(error, "controller layer references invalid eye/swapchain image");
    const auto &target = targets[eye];
    VkClearValue clears[2]{};
    clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = renderPass;
    begin.framebuffer = target.framebuffers[imageIndex];
    begin.renderArea.extent = {target.swapchain->width(), target.swapchain->height()};
    begin.clearValueCount = 2;
    begin.pClearValues = clears;
    vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0, 0, static_cast<float>(target.swapchain->width()),
                        static_cast<float>(target.swapchain->height()), 0, 1};
    VkRect2D scissor{{0, 0}, {target.swapchain->width(), target.swapchain->height()}};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const Mat4 vp = multiply(projectionMatrix(view.fov), inversePoseMatrix(view.pose));
    for (const auto &model : models) {
        if (!model.poseValid || !model.gltf) continue;
        const Mat4 root = poseMatrix(model.pose);
        const cgltf_scene *scene = model.gltf->scene;
        if (scene) {
            for (cgltf_size i = 0; i < scene->nodes_count; ++i)
                if (!drawNode(command, model, scene->nodes[i], root, vp, error)) {
                    vkCmdEndRenderPass(command);
                    return false;
                }
        } else {
            for (cgltf_size i = 0; i < model.gltf->nodes_count; ++i)
                if (!model.gltf->nodes[i].parent &&
                    !drawNode(command, model, &model.gltf->nodes[i], root, vp, error)) {
                    vkCmdEndRenderPass(command);
                    return false;
                }
        }
    }
    if (rayVertices.handle && rayIndices.handle && whiteTexture.descriptor) {
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(command, 0, 1, &rayVertices.handle, &offset);
        vkCmdBindIndexBuffer(command, rayIndices.handle, 0, VK_INDEX_TYPE_UINT32);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
            pipelineLayout, 0, 1, &whiteTexture.descriptor, 0, nullptr);
        for (size_t hand = 0; hand < aimTracked.size(); ++hand) {
            if (!aimTracked[hand]) continue;
            Mat4 rayScale = identity();
            rayScale.v[10] = std::clamp(rayDistances[hand] / 3.5f, 0.02f, 1.0f);
            struct Push { Mat4 mvp; std::array<float, 4> color; } push{
                multiply(vp, multiply(poseMatrix(aimPoses[hand]), rayScale)),
                rayPressed[hand] ? std::array<float, 4>{1.0f, 1.0f, 1.0f, 0.95f} :
                    std::array<float, 4>{0.72f, 0.88f, 1.0f, 0.7f}};
            vkCmdPushConstants(command, pipelineLayout,
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                0, sizeof(push), &push);
            vkCmdDrawIndexed(command, 24, 1, 0, 0, 0);
        }
    }
    vkCmdEndRenderPass(command);
    return true;
}

VrVulkanControllerModels::VrVulkanControllerModels() = default;

VrVulkanControllerModels::~VrVulkanControllerModels() {
    destroy();
}

bool VrVulkanControllerModels::create(
    XrInstance instance, XrSession session, XrSpace baseSpace,
    const OpenXrVulkanContext &vulkan,
    const std::vector<OpenXrVulkanSwapchain *> &viewSwapchains,
    std::function<void(const std::string &)> logger,
    std::string *error) {
    destroy();
    if (instance == XR_NULL_HANDLE || session == XR_NULL_HANDLE ||
        baseSpace == XR_NULL_HANDLE || viewSwapchains.empty())
        return fail(error, "invalid OpenXR resources for runtime controller models");
    auto impl = std::make_unique<Impl>();
    impl->instance = instance;
    impl->session = session;
    impl->baseSpace = baseSpace;
    impl->physicalDevice = vulkan.physicalDevice();
    impl->device = vulkan.device();
    impl->queue = vulkan.queue();
    impl->queueFamily = vulkan.queueFamilyIndex();
    impl->vulkan = const_cast<OpenXrVulkanContext *>(&vulkan);
    if (viewSwapchains.front()) impl->format = viewSwapchains.front()->format();
    if (impl->format == VK_FORMAT_UNDEFINED)
        return fail(error, "runtime controller model target has no Vulkan format");
    const auto load = [instance](const char *name, auto *function) {
        PFN_xrVoidFunction address = nullptr;
        if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &address)) || !address) return false;
        *function = reinterpret_cast<std::remove_reference_t<decltype(*function)>>(address);
        return true;
    };
    impl->supported =
        load("xrEnumerateInteractionRenderModelIdsEXT", &impl->enumerateIds) &&
        load("xrCreateRenderModelEXT", &impl->createModel) &&
        load("xrDestroyRenderModelEXT", &impl->destroyModelFunc) &&
        load("xrGetRenderModelPropertiesEXT", &impl->getModelProperties) &&
        load("xrCreateRenderModelSpaceEXT", &impl->createModelSpace) &&
        load("xrCreateRenderModelAssetEXT", &impl->createAsset) &&
        load("xrDestroyRenderModelAssetEXT", &impl->destroyAsset) &&
        load("xrGetRenderModelAssetDataEXT", &impl->getAssetData) &&
        load("xrGetRenderModelAssetPropertiesEXT", &impl->getAssetProperties) &&
        load("xrGetRenderModelStateEXT", &impl->getModelState) &&
        load("xrGetRenderModelPoseTopLevelUserPathEXT", &impl->getModelUserPath);
    if (!impl->supported) {
        if (error) *error = "SteamVR runtime render-model extension functions are incomplete";
        return false;
    }
    impl->logger = std::move(logger);
    impl->log("event=VULKAN_CONTROLLER_INIT stage=pipeline");
    if (!impl->createPipeline(error)) {
        impl_ = std::move(impl);
        destroy();
        return false;
    }
    impl->log("event=VULKAN_CONTROLLER_INIT stage=targets");
    if (!impl->createTargets(viewSwapchains, error)) {
        impl_ = std::move(impl);
        destroy();
        return false;
    }
    impl->log("event=VULKAN_CONTROLLER_INIT stage=texture");
    if (!impl->createTexture(std::array<uint8_t, 4>{255, 255, 255, 255}.data(), 1, 1,
                             &impl->whiteTexture, error)) {
        impl_ = std::move(impl);
        destroy();
        return false;
    }
    // Two crossed, narrow quads remain visible from either eye and follow the
    // OpenXR aim pose, independently of render-model availability.
    const Impl::Vertex ray[] = {
        {{-0.002f, 0.0f, -0.04f}, {0, 0}}, {{0.002f, 0.0f, -0.04f}, {1, 0}},
        {{-0.002f, 0.0f, -3.5f}, {0, 1}}, {{0.002f, 0.0f, -3.5f}, {1, 1}},
        {{0.0f, -0.002f, -0.04f}, {0, 0}}, {{0.0f, 0.002f, -0.04f}, {1, 0}},
        {{0.0f, -0.002f, -3.5f}, {0, 1}}, {{0.0f, 0.002f, -3.5f}, {1, 1}},
        {{-0.015f, -0.003f, -3.5f}, {0, 0}}, {{0.015f, -0.003f, -3.5f}, {1, 0}},
        {{-0.015f, 0.003f, -3.5f}, {0, 1}}, {{0.015f, 0.003f, -3.5f}, {1, 1}},
        {{-0.003f, -0.015f, -3.5f}, {0, 0}}, {{0.003f, -0.015f, -3.5f}, {1, 0}},
        {{-0.003f, 0.015f, -3.5f}, {0, 1}}, {{0.003f, 0.015f, -3.5f}, {1, 1}},
    };
    const uint32_t rayIndices[] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7,
                                   8, 9, 10, 10, 9, 11, 12, 13, 14, 14, 13, 15};
    if (!impl->createBuffer(sizeof(ray), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            ray, &impl->rayVertices, error) ||
        !impl->createBuffer(sizeof(rayIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                            rayIndices, &impl->rayIndices, error)) {
        impl_ = std::move(impl);
        destroy();
        return false;
    }
    const char *paths[] = {"/user/hand/left", "/user/hand/right"};
    for (size_t i = 0; i < impl->userPaths.size(); ++i)
        xrStringToPath(instance, paths[i], &impl->userPaths[i]);
    impl_ = std::move(impl);
    impl_->log("event=VULKAN_CONTROLLER_INIT stage=await-session");
    impl_->log("event=VULKAN_CONTROLLER_INIT stage=complete");
    available_ = true;
    return true;
}

void VrVulkanControllerModels::update(XrTime displayTime, bool modelListChanged,
    const std::array<XrPosef, 2> &aimPoses, const std::array<bool, 2> &aimTracked,
    const std::array<float, 2> &rayDistances, const std::array<bool, 2> &pressed) {
    if (impl_ && available_)
        impl_->update(displayTime, modelListChanged, aimPoses, aimTracked, rayDistances, pressed);
}

bool VrVulkanControllerModels::record(
    VkCommandBuffer commandBuffer, uint32_t eye, uint32_t imageIndex,
    const XrView &view, std::string *error) const {
    return !available_ || !impl_ || !impl_->hasVisibleModels() ||
        impl_->record(commandBuffer, eye, imageIndex, view, error);
}

bool VrVulkanControllerModels::hasVisibleModels() const {
    return impl_ && impl_->hasVisibleModels();
}

void VrVulkanControllerModels::destroy() {
    if (!impl_) { available_ = false; return; }
    auto &impl = *impl_;
    if (impl.device != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> queueLock(impl.vulkan->queueMutex());
        vkDeviceWaitIdle(impl.device);
    }
    for (auto &model : impl.models) impl.destroyRuntimeModel(model);
    impl.models.clear();
    if (impl.rayVertices.handle) vkDestroyBuffer(impl.device, impl.rayVertices.handle, nullptr);
    if (impl.rayVertices.memory) vkFreeMemory(impl.device, impl.rayVertices.memory, nullptr);
    if (impl.rayIndices.handle) vkDestroyBuffer(impl.device, impl.rayIndices.handle, nullptr);
    if (impl.rayIndices.memory) vkFreeMemory(impl.device, impl.rayIndices.memory, nullptr);
    const auto destroyTexture = [&](Impl::Texture &texture) {
        if (texture.descriptor && impl.descriptorPool)
            vkFreeDescriptorSets(impl.device, impl.descriptorPool, 1, &texture.descriptor);
        if (texture.view) vkDestroyImageView(impl.device, texture.view, nullptr);
        if (texture.image) vkDestroyImage(impl.device, texture.image, nullptr);
        if (texture.memory) vkFreeMemory(impl.device, texture.memory, nullptr);
        texture = {};
    };
    destroyTexture(impl.whiteTexture);
    for (auto &target : impl.targets) {
        for (VkFramebuffer framebuffer : target.framebuffers)
            vkDestroyFramebuffer(impl.device, framebuffer, nullptr);
        for (const auto &depth : target.depths) {
            if (depth.view) vkDestroyImageView(impl.device, depth.view, nullptr);
            if (depth.image) vkDestroyImage(impl.device, depth.image, nullptr);
            if (depth.memory) vkFreeMemory(impl.device, depth.memory, nullptr);
        }
        for (VkImageView view : target.views) vkDestroyImageView(impl.device, view, nullptr);
    }
    if (impl.pipeline) vkDestroyPipeline(impl.device, impl.pipeline, nullptr);
    if (impl.pipelineLayout) vkDestroyPipelineLayout(impl.device, impl.pipelineLayout, nullptr);
    if (impl.renderPass) vkDestroyRenderPass(impl.device, impl.renderPass, nullptr);
    if (impl.descriptorPool) vkDestroyDescriptorPool(impl.device, impl.descriptorPool, nullptr);
    if (impl.descriptorLayout) vkDestroyDescriptorSetLayout(impl.device, impl.descriptorLayout, nullptr);
    if (impl.sampler) vkDestroySampler(impl.device, impl.sampler, nullptr);
    if (impl.uploadFence) vkDestroyFence(impl.device, impl.uploadFence, nullptr);
    if (impl.uploadPool) vkDestroyCommandPool(impl.device, impl.uploadPool, nullptr);
    impl_.reset();
    available_ = false;
}

} // namespace nuvio
