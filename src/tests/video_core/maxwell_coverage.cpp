// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "common/settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
using namespace Shader;

constexpr u64 Coverage = 0xefe8e0008007ff00ULL;
constexpr u64 MyIndex = 0xefe8e0028007ff00ULL;
constexpr u64 ConvertToFloat = 0x5cb8000000070a00ULL;
constexpr u64 AlphaOne = 0x0103f8000007f003ULL;
constexpr u64 Exit = 0xe30000000007000fULL;

class Fragment final : public VideoCommon::GenericEnvironment {
public:
    explicit Fragment(u64 instruction = Coverage, bool opaque = true) {
        stage = Stage::Fragment;
        sph.ps.omap.target = 9;
        initial_offset = sizeof(sph);
        code.resize(initial_offset / sizeof(u64), Coverage);
        code.insert(code.end(), {instruction, ConvertToFloat, Coverage,
                                 opaque ? AlphaOne : 0x010000000007f003ULL, Exit, Coverage});
        cached_lowest = 0;
        cached_highest = static_cast<u32>((code.size() - 1) * sizeof(u64));
    }

    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    TextureType ReadTextureType(u32) override {
        return {};
    }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return {};
    }
};

struct Module {
    std::vector<u32> words;
    Info info;
};

Module Compile(Fragment env, RuntimeInfo runtime = {}, bool support_post_depth = false) {
    ObjectPool<IR::Inst> insts{512};
    ObjectPool<IR::Block> blocks{16};
    ObjectPool<Maxwell::Flow::Block> flow{16};
    Maxwell::Flow::CFG cfg{env, flow, sizeof(ProgramHeader)};
    auto program = Maxwell::TranslateProgram(insts, blocks, env, cfg, HostTranslateInfo{});
    Backend::Bindings bindings;
    Profile profile{.supported_spirv = 0x00010300};
    profile.support_post_depth_coverage = support_post_depth;
    return {Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings), program.info};
}

struct Draw {
    VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_4_BIT};
    float width{1};
    u32 sample_mask{~0U};
    u32 shading{};
    bool depth{};
    bool early{};
    bool post{};
    bool alpha_to_coverage{};
    bool opaque{true};
    Settings::ResolutionSetup scale{Settings::ResolutionSetup::Res1X};
};

struct Renderer {
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device{*test.device};
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker state;
    Vulkan::Scheduler scheduler{device, state};

    float Read(Draw draw) {
        const auto& logical = device.GetLogical();
        const auto fragment =
            Compile(Fragment{Coverage, draw.opaque},
                    {.force_early_z = draw.early, .post_depth_coverage = draw.post},
                    device.IsExtPostDepthCoverageSupported());
        const auto vert = Vulkan::BuildShader(device, FULL_SCREEN_TRIANGLE_VERT_SPV);
        const auto frag = Vulkan::BuildShader(device, fragment.words);
        const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
        const auto layout = logical.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
        Settings::ResolutionScalingInfo scaling{};
        Settings::TranslateResolutionInfo(draw.scale, scaling);
        const u32 size = scaling.ScaleUp(1U);
        const VkRect2D area{{0, 0}, {size, size}};
        const bool resolve = draw.samples != VK_SAMPLE_COUNT_1_BIT;
        const u32 count = resolve ? 3 : 2;
        std::array<Vulkan::vk::Image, 3> images;
        std::array<Vulkan::vk::ImageView, 3> views;
        std::array<VkImageView, 3> handles;
        std::array<VkAttachmentDescription, 3> attachments{};
        for (u32 i = 0; i < count; ++i) {
            const bool depth = i == 1;
            const auto format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT;
            const auto samples = i == 2 ? VK_SAMPLE_COUNT_1_BIT : draw.samples;
            const auto aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const VkImageUsageFlags usage =
                depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                      : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            images[i] = allocator.CreateImage({
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = format,
                .extent = {size, size, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = samples,
                .usage = usage,
            });
            views[i] = logical.CreateImageView({
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = *images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = format,
                .subresourceRange = {aspect, 0, 1, 0, 1},
            });
            handles[i] = *views[i];
            attachments[i] = {
                .format = format,
                .samples = samples,
                .loadOp = i == 2 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .finalLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                     : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            };
        }
        const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        const VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        const VkAttachmentReference target{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        const VkSubpassDescription subpass{
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color,
            .pResolveAttachments = resolve ? &target : nullptr,
            .pDepthStencilAttachment = &depth_ref,
        };
        const VkSubpassDependency dependency{0,
                                             VK_SUBPASS_EXTERNAL,
                                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                             VK_ACCESS_TRANSFER_READ_BIT};
        const auto pass = logical.CreateRenderPass({
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = count,
            .pAttachments = attachments.data(),
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = 1,
            .pDependencies = &dependency,
        });
        const auto framebuffer = logical.CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = *pass,
            .attachmentCount = count,
            .pAttachments = handles.data(),
            .width = size,
            .height = size,
            .layers = 1,
        });

        const auto pipeline = [&](bool prime_depth) {
            const std::array stages{
                VkPipelineShaderStageCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_VERTEX_BIT,
                    .module = *vert,
                    .pName = "main"},
                VkPipelineShaderStageCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = *frag,
                    .pName = "main"},
            };
            const VkPipelineVertexInputStateCreateInfo input{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            const VkPipelineInputAssemblyStateCreateInfo assembly{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
            const float scale = static_cast<float>(size);
            const VkViewport viewport{-4 * scale, -4 * scale, (4 + draw.width) * scale, 8 * scale,
                                      0, 1};
            const VkPipelineViewportStateCreateInfo viewport_state{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                .viewportCount = 1,
                .pViewports = &viewport,
                .scissorCount = 1,
                .pScissors = &area};
            const VkPipelineRasterizationStateCreateInfo raster{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .lineWidth = 1.0f};
            const u32 mask = prime_depth ? 0xaU : draw.sample_mask;
            const u32 shading = Vulkan::SampleShadingPercent(fragment.info, draw.shading);
            const VkPipelineMultisampleStateCreateInfo msaa{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = draw.samples,
                .sampleShadingEnable = shading > 0,
                .minSampleShading = static_cast<float>(shading) / 100.0f,
                .pSampleMask = &mask,
                .alphaToCoverageEnable = draw.alpha_to_coverage,
            };
            const VkPipelineDepthStencilStateCreateInfo depth_state{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                .depthTestEnable = draw.depth,
                .depthWriteEnable = prime_depth,
                .depthCompareOp = VK_COMPARE_OP_LESS,
            };
            const VkPipelineColorBlendAttachmentState blend{
                .colorWriteMask =
                    prime_depth ? 0U : VkColorComponentFlags{VK_COLOR_COMPONENT_R_BIT}};
            const VkPipelineColorBlendStateCreateInfo blend_state{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = 1,
                .pAttachments = &blend};
            return logical.CreateGraphicsPipeline({
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .stageCount = prime_depth ? 1U : 2U,
                .pStages = stages.data(),
                .pVertexInputState = &input,
                .pInputAssemblyState = &assembly,
                .pViewportState = &viewport_state,
                .pRasterizationState = &raster,
                .pMultisampleState = &msaa,
                .pDepthStencilState = &depth_state,
                .pColorBlendState = &blend_state,
                .layout = *layout,
                .renderPass = *pass,
            });
        };
        const auto prime = draw.depth ? pipeline(true) : Vulkan::vk::Pipeline{};
        const auto read = pipeline(false);
        auto result = allocator.CreateBuffer({.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                              .size = sizeof(float),
                                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT},
                                             Vulkan::MemoryUsage::Download);
        scheduler.Record([&](Vulkan::vk::CommandBuffer cmd) {
            std::array<VkClearValue, 2> clear{};
            clear[1].depthStencil.depth = 1;
            cmd.BeginRenderPass({.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                 .renderPass = *pass,
                                 .framebuffer = *framebuffer,
                                 .renderArea = area,
                                 .clearValueCount = 2,
                                 .pClearValues = clear.data()},
                                VK_SUBPASS_CONTENTS_INLINE);
            cmd.PushConstants(*layout, VK_SHADER_STAGE_VERTEX_BIT, std::array<float, 4>{});
            if (draw.depth) {
                cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *prime);
                cmd.Draw(3, 1, 0, 0);
            }
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *read);
            cmd.Draw(3, 1, 0, 0);
            cmd.EndRenderPass();
            const VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                         .imageExtent = {1, 1, 1}};
            cmd.CopyImageToBuffer(*images[resolve ? 2 : 0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  *result, copy);
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                                VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                                VK_ACCESS_HOST_READ_BIT});
        });
        scheduler.Finish();
        result.Invalidate();
        float value;
        std::memcpy(&value, result.Mapped().data(), sizeof(value));
        return value;
    }
};

bool Has(const Module& module, spv::Op opcode, u32 operand, u32 value) {
    const auto& words = module.words;
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
        if ((words[i] & 0xffff) == static_cast<u32>(opcode) && (words[i] >> 16) > operand &&
            words[i + operand] == value) {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE("Maxwell PIXLD.COVMASK reads fragment coverage", "[video_core][maxwell][coverage]") {
    const auto pre = Compile(Fragment{});
    CHECK(pre.info.uses_sample_mask);
    CHECK_FALSE(pre.info.uses_sample_id);
    CHECK_FALSE(Has(pre, spv::Op::OpCapability, 1, u32(spv::Capability::SampleRateShading)));
    CHECK_FALSE(Has(pre, spv::Op::OpExecutionMode, 2, u32(spv::ExecutionMode::EarlyFragmentTests)));
    const RuntimeInfo after{.post_depth_coverage = true};
    REQUIRE_THROWS_AS(Compile(Fragment{}, after), NotImplementedException);
    const auto post = Compile(Fragment{}, after, true);
    CHECK(Has(post, spv::Op::OpExecutionMode, 2, u32(spv::ExecutionMode::PostDepthCoverage)));
    CHECK(Has(post, spv::Op::OpExecutionMode, 2, u32(spv::ExecutionMode::EarlyFragmentTests)));
    CHECK(Fragment{}.HasCoverageMask());
    CHECK_FALSE(Fragment{MyIndex}.HasCoverageMask());
    const auto other = Compile(Fragment{MyIndex});
    CHECK(other.words == Compile(Fragment{MyIndex}, after).words);
    CHECK(Vulkan::SampleShadingPercent(other.info, 100) == 100);
    CHECK(Vulkan::SampleShadingPercent(pre.info, 100) == 0);
    CHECK_THROWS_AS(Compile(Fragment{Coverage ^ (1ULL << 45)}), NotImplementedException);
    CHECK_THROWS_AS(Compile(Fragment{Coverage ^ (1ULL << 8)}), NotImplementedException);
    CHECK_THROWS_AS(Compile(Fragment{Coverage | (1ULL << 20)}), NotImplementedException);
    CHECK_THROWS_AS(Compile(Fragment{0xefe8e0010007ff00ULL}), NotImplementedException);
}

TEST_CASE("Only coverage readers key the post-Z mask", "[video_core][maxwell][coverage]") {
    const Vulkan::GraphicsPipelineCacheKey baseline{};
    auto key = baseline;
    key.SetPostDepthCoverage(Fragment{}.HasCoverageMask(), 2);
    CHECK(key == baseline);
    key.SetPostDepthCoverage(Fragment{}.HasCoverageMask(), 1);
    CHECK(key != baseline);
    CHECK(key.Hash() != baseline.Hash());
    key.SetPostDepthCoverage(Fragment{MyIndex}.HasCoverageMask(), 1);
    CHECK(key == baseline);
    CHECK(key.Hash() == baseline.Hash());
}

TEST_CASE("Maxwell coverage is the whole pixel mask", "[video_core][maxwell][coverage]") {
    Renderer renderer;
    CHECK(renderer.Read({.samples = VK_SAMPLE_COUNT_1_BIT}) == 1);
    const auto limits = renderer.device.GetPhysical().GetProperties().limits;
    if (!(limits.framebufferColorSampleCounts & limits.framebufferDepthSampleCounts &
          VK_SAMPLE_COUNT_4_BIT) ||
        !limits.standardSampleLocations) {
        SKIP("No standard 4x color/depth samples");
    }
    for (u32 shading : {0U, 50U, 100U}) {
        CAPTURE(shading);
        CHECK(renderer.Read({.shading = shading}) == 15);
        CHECK(renderer.Read({.width = 0.5f, .shading = shading}) == 5 * 0.5f);
        CHECK(renderer.Read({.width = 0.25f, .shading = shading}) == 4 * 0.25f);
        CHECK(renderer.Read({.sample_mask = 0xb, .shading = shading}) == 11 * 0.75f);
        CHECK(renderer.Read({.shading = shading, .depth = true}) == 15 * 0.5f);
        CHECK(renderer.Read({.shading = shading, .depth = true, .early = true}) == 15 * 0.5f);
        if (renderer.device.IsExtPostDepthCoverageSupported()) {
            CHECK(renderer.Read({.shading = shading, .depth = true, .post = true}) == 5 * 0.5f);
            CHECK(renderer.Read({.shading = shading, .depth = true, .early = true, .post = true}) ==
                  5 * 0.5f);
        }
    }
    CHECK(renderer.Read({.width = 0.5f, .scale = Settings::ResolutionSetup::Res2X}) == 15);
    CHECK(renderer.Read({.alpha_to_coverage = true}) == 15);
    CHECK(renderer.Read({.alpha_to_coverage = true, .opaque = false}) == 0);
}
