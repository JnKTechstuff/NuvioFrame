#include "vr_vulkan_projection.h"
#include "vr_projection_spv.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace nuvio {
namespace {

static_assert(sizeof(VrVulkanProjectionParams) <= 128,
              "projection push constants exceed Vulkan's minimum guaranteed limit");
static_assert(offsetof(VrVulkanProjectionParams, outputSrgb) == 64,
              "projection push constants must match the fragment shader layout");

bool fail(std::string *error, const std::string &message) {
    if (error) *error = message;
    return false;
}

std::string vkError(const char *operation, VkResult result) {
    return std::string(operation) + " VkResult=" + std::to_string(static_cast<int>(result));
}

VkShaderModule createShader(VkDevice device, const uint32_t *code, size_t bytes,
                            std::string *error) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = bytes;
    info.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    const VkResult result = vkCreateShaderModule(device, &info, nullptr, &module);
    if (result != VK_SUCCESS) fail(error, vkError("vkCreateShaderModule", result));
    return module;
}

} // namespace

VrVulkanProjection::~VrVulkanProjection() {
    destroy();
}

bool VrVulkanProjection::create(
    VkDevice device, VkImageView sourceView,
    const std::vector<OpenXrVulkanSwapchain *> &eyeSwapchains,
    std::string *error) {
    destroy();
    if (device == VK_NULL_HANDLE || sourceView == VK_NULL_HANDLE || eyeSwapchains.empty()) {
        return fail(error, "Vulkan projection requires a device, sampled source, and eye swapchains");
    }
    device_ = device;
    const VkFormat targetFormat = eyeSwapchains.front()->format();
    outputSrgb_ = targetFormat == VK_FORMAT_R8G8B8A8_SRGB ||
                  targetFormat == VK_FORMAT_B8G8R8A8_SRGB;

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    VkResult result = vkCreateSampler(device_, &samplerInfo, nullptr, &sourceSampler_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateSampler", result));

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo descriptorInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptorInfo.bindingCount = 1;
    descriptorInfo.pBindings = &binding;
    result = vkCreateDescriptorSetLayout(device_, &descriptorInfo, nullptr, &descriptorLayout_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateDescriptorSetLayout", result));

    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    result = vkCreateDescriptorPool(device_, &poolInfo, nullptr, &descriptorPool_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateDescriptorPool", result));
    VkDescriptorSetAllocateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setInfo.descriptorPool = descriptorPool_;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts = &descriptorLayout_;
    result = vkAllocateDescriptorSets(device_, &setInfo, &descriptorSet_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkAllocateDescriptorSets", result));
    VkDescriptorImageInfo descriptorImage{};
    descriptorImage.sampler = sourceSampler_;
    descriptorImage.imageView = sourceView;
    descriptorImage.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet descriptorWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    descriptorWrite.dstSet = descriptorSet_;
    descriptorWrite.dstBinding = 0;
    descriptorWrite.descriptorCount = 1;
    descriptorWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    descriptorWrite.pImageInfo = &descriptorImage;
    vkUpdateDescriptorSets(device_, 1, &descriptorWrite, 0, nullptr);

    VkAttachmentDescription attachment{};
    attachment.format = eyeSwapchains.front()->format();
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    const std::array<VkSubpassDependency, 2> dependencies{{
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         0, 0},
    }};
    VkRenderPassCreateInfo renderPassInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    renderPassInfo.attachmentCount = 1;
    renderPassInfo.pAttachments = &attachment;
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = static_cast<uint32_t>(dependencies.size());
    renderPassInfo.pDependencies = dependencies.data();
    result = vkCreateRenderPass(device_, &renderPassInfo, nullptr, &renderPass_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateRenderPass", result));

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(VrVulkanProjectionParams);
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &descriptorLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    result = vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &pipelineLayout_);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreatePipelineLayout", result));

    VkShaderModule vertex = createShader(device_, kVrProjectionVertSpv,
                                         kVrProjectionVertSpvSize, error);
    if (!vertex) return false;
    VkShaderModule fragment = createShader(device_, kVrProjectionFragSpv,
                                           kVrProjectionFragSpvSize, error);
    if (!fragment) {
        vkDestroyShaderModule(device_, vertex, nullptr);
        return false;
    }
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
         VK_SHADER_STAGE_VERTEX_BIT, vertex, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
         VK_SHADER_STAGE_FRAGMENT_BIT, fragment, "main", nullptr},
    }};
    VkPipelineVertexInputStateCreateInfo vertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;
    const std::array<VkDynamicState, 2> dynamicStates{{
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}};
    VkPipelineDynamicStateCreateInfo dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamic.pDynamicStates = dynamicStates.data();
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = static_cast<uint32_t>(stages.size());
    pipelineInfo.pStages = stages.data();
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewport;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &blend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = pipelineLayout_;
    pipelineInfo.renderPass = renderPass_;
    pipelineInfo.subpass = 0;
    result = vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline_);
    vkDestroyShaderModule(device_, fragment, nullptr);
    vkDestroyShaderModule(device_, vertex, nullptr);
    if (result != VK_SUCCESS) return fail(error, vkError("vkCreateGraphicsPipelines", result));

    eyes_.reserve(eyeSwapchains.size());
    for (const auto *swapchain : eyeSwapchains) {
        if (!swapchain || !swapchain->handle() || swapchain->format() != attachment.format ||
            !swapchain->imageCount() || !swapchain->width() || !swapchain->height()) {
            return fail(error, "Vulkan projection eye swapchain is incomplete or has a different format");
        }
        EyeTargets targets;
        targets.width = swapchain->width();
        targets.height = swapchain->height();
        targets.views.reserve(swapchain->imageCount());
        targets.framebuffers.reserve(swapchain->imageCount());
        for (size_t index = 0; index < swapchain->imageCount(); ++index) {
            VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            viewInfo.image = swapchain->image(static_cast<uint32_t>(index));
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = swapchain->format();
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.layerCount = 1;
            VkImageView view = VK_NULL_HANDLE;
            result = vkCreateImageView(device_, &viewInfo, nullptr, &view);
            if (result != VK_SUCCESS) {
                eyes_.push_back(std::move(targets));
                return fail(error, vkError("vkCreateImageView(OpenXR)", result));
            }
            targets.views.push_back(view);
            VkFramebufferCreateInfo framebufferInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            framebufferInfo.renderPass = renderPass_;
            framebufferInfo.attachmentCount = 1;
            framebufferInfo.pAttachments = &view;
            framebufferInfo.width = targets.width;
            framebufferInfo.height = targets.height;
            framebufferInfo.layers = 1;
            VkFramebuffer framebuffer = VK_NULL_HANDLE;
            result = vkCreateFramebuffer(device_, &framebufferInfo, nullptr, &framebuffer);
            if (result != VK_SUCCESS) {
                eyes_.push_back(std::move(targets));
                return fail(error, vkError("vkCreateFramebuffer(OpenXR)", result));
            }
            targets.framebuffers.push_back(framebuffer);
        }
        eyes_.push_back(std::move(targets));
    }
    return true;
}

void VrVulkanProjection::destroy() {
    if (device_ != VK_NULL_HANDLE) {
        for (auto &eye : eyes_) {
            for (VkFramebuffer framebuffer : eye.framebuffers)
                vkDestroyFramebuffer(device_, framebuffer, nullptr);
            for (VkImageView view : eye.views) vkDestroyImageView(device_, view, nullptr);
        }
        if (pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(device_, pipeline_, nullptr);
        if (pipelineLayout_ != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
        if (renderPass_ != VK_NULL_HANDLE) vkDestroyRenderPass(device_, renderPass_, nullptr);
        if (descriptorPool_ != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
        if (descriptorLayout_ != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
        if (sourceSampler_ != VK_NULL_HANDLE) vkDestroySampler(device_, sourceSampler_, nullptr);
    }
    eyes_.clear();
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    renderPass_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    descriptorSet_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
    sourceSampler_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
}

bool VrVulkanProjection::recordSourceReadTransition(
    VkCommandBuffer commandBuffer, VkImage sourceImage,
    VkImageLayout previousLayout, std::string *error) const {
    if (commandBuffer == VK_NULL_HANDLE || sourceImage == VK_NULL_HANDLE ||
        previousLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return fail(error, "Vulkan projection source image/layout is invalid");
    }
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = previousLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = sourceImage;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &barrier);
    return true;
}

bool VrVulkanProjection::recordEye(
    VkCommandBuffer commandBuffer, uint32_t eye, uint32_t imageIndex,
    const VrVulkanProjectionParams &params, std::string *error) const {
    if (commandBuffer == VK_NULL_HANDLE || eye >= eyes_.size() ||
        imageIndex >= eyes_[eye].framebuffers.size() || pipeline_ == VK_NULL_HANDLE) {
        return fail(error, "Vulkan projection command references an invalid eye/image/pipeline");
    }
    if (params.eyeIndex != static_cast<int32_t>(eye)) {
        return fail(error, "Vulkan projection eye index does not match its target swapchain");
    }
    const auto &target = eyes_[eye];
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = renderPass_;
    begin.framebuffer = target.framebuffers[imageIndex];
    begin.renderArea.extent = {target.width, target.height};
    vkCmdBeginRenderPass(commandBuffer, &begin, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(target.width),
                        static_cast<float>(target.height), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {target.width, target.height}};
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipelineLayout_, 0, 1, &descriptorSet_, 0, nullptr);
    VrVulkanProjectionParams outputParams = params;
    outputParams.outputSrgb = outputSrgb_ ? 1 : 0;
    vkCmdPushConstants(commandBuffer, pipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(outputParams), &outputParams);
    vkCmdDraw(commandBuffer, 3, 1, 0, 0);
    vkCmdEndRenderPass(commandBuffer);
    return true;
}

} // namespace nuvio
