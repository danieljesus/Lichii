// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/literals.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "shader_recompiler/vtx/shader_info.h"
#include "tests/nvn/ampere_exec.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/nvn/guest_memory.h"
#include "video_core/nvn/queue_sync.h"
#include "video_core/nvn/record.h"
#include "video_core/nvn/shader/nvn_program_map.h"
#include "video_core/nvn/sink.h"
#include "video_core/nvn/state_layouts.h"
#include "video_core/renderer_vulkan/nvn/nvn_context.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_texture_layout.h"
#include "video_core/renderer_vulkan/nvn/nvn_viewport.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

namespace VC = VideoCommon::Nvn;
using namespace Common::Literals;
using namespace std::chrono_literals;
using NvnTest::HeadlessVulkan;

class FakeMemory final : public VC::GuestMemory {
public:
    u8* Add(u64 va, size_t size, size_t alignment = 4096) {
        Region region;
        region.base = va;
        region.size = size;
        region.raw.resize(size + alignment);
        const auto raw = reinterpret_cast<uintptr_t>(region.raw.data());
        region.data = reinterpret_cast<u8*>((raw + alignment - 1) / alignment * alignment);
        std::memset(region.data, 0, size);
        regions.push_back(std::move(region));
        return regions.back().data;
    }
    bool Read(u64 va, void* dst, size_t size) override {
        const u8* source = Find(va, size);
        if (!source) {
            return false;
        }
        std::memcpy(dst, source, size);
        return true;
    }
    bool Write(u64 va, const void* src, size_t size) override {
        u8* target = Find(va, size);
        if (!target) {
            return false;
        }
        std::memcpy(target, src, size);
        return true;
    }
    u8* Pointer(u64 va) override {
        return Find(va, 1);
    }
    u8* GetSpan(u64 va, size_t size) override {
        return Find(va, size);
    }
    u64 Track(u64 va, u64) override {
        return track_writes ? va : 0;
    }
    bool track_writes{};

private:
    struct Region {
        u64 base{};
        size_t size{};
        std::vector<u8> raw;
        u8* data{};
    };
    u8* Find(u64 va, size_t size) {
        for (Region& region : regions) {
            if (va >= region.base && va - region.base <= region.size &&
                size <= region.size - (va - region.base)) {
                return region.data + (va - region.base);
            }
        }
        return nullptr;
    }
    std::vector<Region> regions;
};

template <typename T>
void Push(std::vector<u64>& list, VC::Op op, const T& prefix, std::span<const u8> extra = {},
          u16 flags = 0) {
    const size_t bytes = sizeof(T) + extra.size();
    const size_t words = 1 + (bytes + 7) / 8;
    const size_t at = list.size();
    list.resize(at + words, 0);
    auto* header = reinterpret_cast<VC::RecordHeader*>(&list[at]);
    header->op = static_cast<u16>(op);
    header->flags = flags;
    header->size = static_cast<u32>(words * 8);
    auto* payload = reinterpret_cast<u8*>(&list[at + 1]);
    std::memcpy(payload, &prefix, sizeof(T));
    if (!extra.empty()) {
        std::memcpy(payload + sizeof(T), extra.data(), extra.size());
    }
}

void PushEnd(std::vector<u64>& list) {
    const size_t at = list.size();
    list.resize(at + 1, 0);
    auto* header = reinterpret_cast<VC::RecordHeader*>(&list[at]);
    header->op = static_cast<u16>(VC::Op::End);
    header->size = 8;
}

template <typename T>
std::span<const u8> Bytes(const T& value) {
    return {reinterpret_cast<const u8*>(&value), sizeof(T)};
}

VC::Submission MakeSubmission(u64 seq, std::vector<u64> list, std::vector<u64> retained) {
    VC::Submission submission{};
    submission.seq = seq;
    submission.queue = 0;
    submission.lists.push_back(std::move(list));
    submission.retained_serials = std::move(retained);
    return submission;
}

constexpr u64 POOL_CPU_NO_ACCESS = 1;
constexpr u64 POOL_CPU_CACHED = 4;
constexpr u64 TEXTURE_POOL_VA = 0x1000'0000;
constexpr u64 BUFFER_POOL_VA = 0x2000'0000;
constexpr u32 TEX_SIZE = 64;

VC::TextureDesc MakeTexture(u64 serial, s32 format, u64 pool_offset) {
    VC::TextureDesc desc{};
    desc.target = 1;
    desc.format = format;
    desc.width = TEX_SIZE;
    desc.height = TEX_SIZE;
    desc.depth = 1;
    desc.levels = 1;
    desc.serial = serial;
    desc.pool_serial = 1;
    desc.pool_offset = pool_offset;
    return desc;
}

VC::RenderTargetRef Target(u64 serial) {
    VC::RenderTargetRef ref{};
    ref.texture = {.serial = serial, .level = 0, .layer = 0};
    return ref;
}

void SetTargets(std::vector<u64>& list, std::vector<VC::RenderTargetRef> colors,
                std::optional<VC::RenderTargetRef> depth = std::nullopt) {
    std::vector<VC::RenderTargetRef> all = colors;
    if (depth) {
        all.push_back(*depth);
    }
    Push(list, VC::Op::SetRenderTargets,
         VC::SetRenderTargetsPayload{static_cast<u32>(colors.size()), depth ? 1u : 0u},
         {reinterpret_cast<const u8*>(all.data()), all.size() * sizeof(VC::RenderTargetRef)});
}

void ClearColor(std::vector<u64>& list, std::array<float, 4> color, u32 mask = 0xF) {
    VC::ClearColorPayload clear{};
    clear.index = 0;
    clear.mask = mask;
    std::memcpy(clear.color, color.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearColor, clear);
}

void CopyToBuffer(std::vector<u64>& list, u64 texture, u64 buffer) {
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = buffer;
    copy.texture = {.serial = texture, .level = 0, .layer = 0};
    copy.region = {0, 0, 0, TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
}

struct Rig {
    explicit Rig(HeadlessVulkan& vulkan, const Vulkan::Nvn::ContextOptions& options = {})
        : context(*vulkan.device, vulkan.submit_mutex, nullptr, options) {
        texture_bytes = memory.Add(TEXTURE_POOL_VA, 1_MiB);
        readback = memory.Add(BUFFER_POOL_VA, 1_MiB);
        std::memset(readback, 0xCD, 1_MiB);
        context.SetGuestMemory(&memory);
        context.CreatePool({.serial = 1, .guest_address = TEXTURE_POOL_VA, .size = 1_MiB,
                            .flags = POOL_CPU_NO_ACCESS});
        context.CreatePool({.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 1_MiB,
                            .flags = POOL_CPU_CACHED});
    }

    void Run(std::vector<u64> list, std::vector<u64> retained) {
        PushEnd(list);
        context.Submit(MakeSubmission(++seq, std::move(list), std::move(retained)));
        REQUIRE(context.Wait(seq, 20s));
    }

    FakeMemory memory;
    Vulkan::Nvn::Context context;
    u8* texture_bytes{};
    u8* readback{};
    u64 seq{};
};

std::array<u8, 4> Texel(const u8* readback, u32 base, u32 x, u32 y) {
    const u8* p = readback + base + (y * TEX_SIZE + x) * 4;
    return {p[0], p[1], p[2], p[3]};
}

bool Near(u8 value, int expected) {
    return std::abs(int(value) - expected) <= 1;
}

}

TEST_CASE("NVN pool uploads follow remapped middle pages", "[nvn][guest-span]") {
    constexpr size_t page = 4096;
    struct SplitMemory final : VC::GuestMemory {
        std::array<u8, 4 * page> bytes{};

        u8* Pointer(u64 va) override {
            constexpr std::array order{0, 2, 1, 3};
            const u64 offset = va - BUFFER_POOL_VA;
            return offset < bytes.size() ? bytes.data() + order[offset / page] * page + offset % page
                                         : nullptr;
        }
        bool Read(u64 va, void* dst, size_t size) override {
            for (size_t i = 0; i < size; ++i) {
                const u8* src = Pointer(va + i);
                if (!src) {
                    return false;
                }
                static_cast<u8*>(dst)[i] = *src;
            }
            return true;
        }
        bool Write(u64, const void*, size_t) override {
            return false;
        }
    } memory;
    for (size_t i = 0; i < 4; ++i) {
        memory.bytes[i * page] = static_cast<u8>(10 + i);
    }

    auto vulkan = std::make_unique<HeadlessVulkan>();
    FakeMemory linear;
    u8* const host = linear.Add(BUFFER_POOL_VA, memory.bytes.size());
    using Impl = Vulkan::Nvn::Context::Impl;
    auto impl = std::make_unique<Impl>(*vulkan->device, vulkan->submit_mutex, nullptr,
                                       Vulkan::Nvn::ContextOptions{});
    impl->guest = &linear;
    CHECK(impl->GuestPointer(BUFFER_POOL_VA + 1, memory.bytes.size() - 1) == host + 1);
    CHECK(impl->GuestPointer(BUFFER_POOL_VA, 0) == nullptr);
    impl->guest = &memory;
    Vulkan::Nvn::Pool pool;
    pool.address = BUFFER_POOL_VA;
    pool.size = memory.bytes.size();
    pool.buffer = impl->CreateHostBuffer(pool.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         Vulkan::MemoryUsage::Download);
    const Impl::PoolUpload ranges[] = {{&pool, 0, pool.size}};
    REQUIRE(impl->UploadPoolRanges(ranges, false));
    pool.buffer.Invalidate();
    const auto out = pool.buffer.Mapped();
    CHECK(std::array{out[0], out[page], out[2 * page], out[3 * page]} ==
          std::array<u8, 4>{10, 12, 11, 13});
}

TEST_CASE("NVN cubemap views cover six faces whatever layer count they name", "[nvn][draw]") {
    using Vulkan::Nvn::TexTarget;
    using Vulkan::Nvn::ViewLayerCount;
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 0, 6) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, false, 0, 0, 6) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 6, 12) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 2, 6) == 4);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, true, 1, 0, 6) == 1);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, true, 4, 3, 6) == 3);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, false, 0, 2, 6) == 4);
}

TEST_CASE("NVN render target views with no layer count cover the remaining layers", "[nvn][draw]") {
    using Vulkan::Nvn::RenderTargetLayerCount;
    CHECK(RenderTargetLayerCount(true, 0, 0, 64) == 64);
    CHECK(RenderTargetLayerCount(true, 0, 10, 64) == 54);
    CHECK(RenderTargetLayerCount(false, 0, 0, 6) == 6);
    CHECK(RenderTargetLayerCount(true, 1, 3, 6) == 1);
    CHECK(RenderTargetLayerCount(true, 4, 3, 6) == 3);
    CHECK(RenderTargetLayerCount(true, 0, 0, 1) == 1);
}

TEST_CASE("NVN draw: a mipmapped 2D texture can be bound through a typed placeholder",
          "[nvn][draw]") {
    using T = VtxShader::TextureType;
    auto source = std::make_shared<Vulkan::Nvn::Storage>();
    source->type = VK_IMAGE_TYPE_2D;
    source->extent = {256, 256, 1};
    source->levels = 9;
    source->layers = 1;
    source->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    source->samples = VK_SAMPLE_COUNT_1_BIT;

    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorArrayCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color3D, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color2D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, true, true));

    source->extent.height = 128;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color3D, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, false));

    source->extent.height = 256;
    source->samples = VK_SAMPLE_COUNT_2_BIT;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    source->samples = VK_SAMPLE_COUNT_1_BIT;
    source->layers = 6;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    source->layers = 1;
    source->host.depth = true;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
}

TEST_CASE("NVN draw: raw memory mirror uploads leave a live render pass", "[nvn][draw][mirror]") {
    using namespace AmpereExec;
    const auto switch2 = Settings::CurrentProgramIsSwitch2();
    const auto fallback = Settings::GetNvnFallbackReason();
    const auto path = Settings::values.graphics_path.GetValue();
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
    };
    Settings::SetCurrentProgramIsSwitch2(true);
    Settings::SetNvnFallbackReason({});
    Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
    auto vulkan = std::make_unique<HeadlessVulkan>();
    const auto& device = *vulkan->device;
    if (!device.IsExtExternalMemoryHostSupported() || !device.IsBufferDeviceAddressSupported() ||
        !device.IsShaderInt64Supported() || !device.IsDescriptorAliasingSupported()) {
        SKIP("Requires host imports and raw global memory");
    }
    ::Rig rig{*vulkan, {.background_backing = false, .barrier_merge = 1}};
    rig.memory.track_writes = true;
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    constexpr u32 value = 0x12345678;
    constexpr u32 storage = VC::StorageBufferBase(VC::ShaderStage::Vertex);
    const std::array program{
        Inst{{0x00047802, BUFFER_POOL_VA, 0x00000f00, Sched}},
        Inst{{0x00057802, 0, 0x00000f00, Sched}}, Ldg(6, 4, 0),
        MovC0(2, storage), MovC0(3, storage + 4), Stg(2, 0, 6), Exit};
    VC::ProgramDesc vertex{.serial = 11, .stage_mask = 1};
    vertex.control[0].resize(0x100);
    vertex.code[0].resize(0x100);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(vertex.control[0].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, VC::GraphicsHeaderBytes + sizeof(program));
    put(0x40, 0x100);
    put(0x44, 0x100);
    vertex.control[0][0x4c] = 12;
    vertex.code[0][1] = 4;
    std::memcpy(vertex.code[0].data() + VC::GraphicsHeaderBytes, program.data(), sizeof(program));
    rig.context.CreateProgram(vertex);

    std::vector<u64> list;
    Push(list, VC::Op::ClearBuffer, VC::ClearBufferPayload{BUFFER_POOL_VA, 4, value});
    SetTargets(list, {Target(10)});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 16, 16}));
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    Push(list, VC::Op::BindProgram, VC::BindProgramPayload{vertex.serial, vertex.stage_mask});
    Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
         Bytes(VC::BufferRange{BUFFER_POOL_VA + 4096, 16}));
    for (u32 i = 0; i < 2; ++i) {
        Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 0, .count = 1, .instance_count = 1});
    }
    rig.Run(std::move(list), {2, 10, 11});
    const auto stats = rig.context.Stats();
    std::vector<VC::SinkStat> rows;
    rig.context.CollectStats(rows);
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
    CHECK(stats.pools_imported == 1);
    CHECK(stats.raw_global_draws == 2);
    CHECK(stats.vram_mirrors == 1);
    CHECK(stats.vram_copy_in_bytes == 1_MiB);
    u32 stored{};
    std::memcpy(&stored, rig.readback + 4096, sizeof(stored));
    CHECK(stored == value);
    const auto passes = std::ranges::find(rows, "render_pass_begins", &VC::SinkStat::reason);
    REQUIRE(passes != rows.end());
    CHECK(passes->count == 2);
}

TEST_CASE("NVN draw: a render target pass clears with a scissor", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{16, 8, 16, 32}));
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    rig.Run(std::move(list), {10});

    const auto inside = Texel(rig.readback, 0, 20, 20);
    CHECK(Near(inside[0], 255));
    CHECK(Near(inside[1], 0));
    CHECK(Near(inside[2], 0));
    CHECK(Near(inside[3], 255));
    for (const auto& [x, y] : {std::pair{15u, 20u}, std::pair{32u, 20u}, std::pair{20u, 7u},
                               std::pair{20u, 40u}, std::pair{0u, 0u}, std::pair{63u, 63u}}) {
        const auto outside = Texel(rig.readback, 0, x, y);
        INFO("texel " << x << "," << y);
        CHECK(Near(outside[0], 51));
        CHECK(Near(outside[1], 102));
        CHECK(Near(outside[2], 153));
        CHECK(Near(outside[3], 204));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN upscale: NDSR reconstructs a sharp edge before the HUD", "[nvn][upscale]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    constexpr s32 r11g11b10_float = 0x3F;
    rig.context.CreateTexture(MakeTexture(10, r11g11b10_float, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    rig.context.CreateTexture(MakeTexture(13, r11g11b10_float, 128 * 1024));
    VC::ProgramDesc network{};
    network.serial = 12;
    network.stage_mask = 1u << 5;
    auto& control = network.control[5];
    control.resize(0x100);
    const auto put = [&](size_t offset, u32 word) {
        std::memcpy(control.data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, 16);
    put(0x40, 16);
    put(0x44, 16);
    control[0x56] = 5;
    put(0x58, 128);
    put(0x5c, 1);
    put(0x60, 1);
    control[0xa9] = 8;
    control[0xb3] = 1;
    control[0xb6] = 2;
    control[0xba] = 0x48;
    network.code[5].resize(16);
    const u32 hmma = VideoCore::Upscaler::Sm86HmmaOpcode;
    std::memcpy(network.code[5].data(), &hmma, sizeof(hmma));
    rig.context.CreateProgram(network);

    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0, 0, 0, 1});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{32, 0, 32, 64}));
    ClearColor(list, {1, 1, 1, 1});
    Push(list, VC::Op::BindProgram, VC::BindProgramPayload{network.serial, network.stage_mask});
    const auto dispatch = [&](u64 input, u64 output, const std::array<u32, 8>& rects) {
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{5, 0, 1}, Bytes(input));
        Push(list, VC::Op::BindImages, VC::BindHandlesPayload{5, 0, 1}, Bytes(output));
        Push(list, VC::Op::PushConstants, VC::PushConstantsPayload{1, 0, sizeof(rects)}, Bytes(rects));
        Push(list, VC::Op::Dispatch, VC::DispatchPayload{1, 1, 1});
    };
    dispatch(1, 3, {16, 16, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA);
    dispatch(2, 3, {0, 0, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    dispatch(1, 2, {16, 16, 31, 31, 8, 8, 47, 47});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 128 * 1024);

    VC::EvaluateDlssPayload previous{};
    previous.input = Target(10);
    previous.output = Target(11);
    previous.input_base = {16, 16};
    previous.input_width = previous.input_height = 32;
    previous.output_width = previous.output_height = 32;
    Push(list, VC::Op::EvaluateDlss, previous);
    dispatch(2, 3, {0, 0, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 192 * 1024);
    PushEnd(list);
    auto submission = MakeSubmission(1, std::move(list), {10, 11, 12, 13});
    submission.texture_pool_snapshot =
        VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, 10, 11, 13})};
    rig.context.Submit(std::move(submission));
    REQUIRE(rig.context.Wait(1, 20s));
    REQUIRE(rig.context.Stats().ops_failed == 0);
    REQUIRE(rig.context.Stats().ops_unsupported == 0);
    const auto red = [&](u32 snapshot, u32 x) {
        return static_cast<int>(Texel(rig.readback, snapshot * 64 * 1024, x, 32)[0]);
    };
    CHECK(red(0, 8) == 0);
    CHECK(red(0, 56) >= 253);
    CHECK(red(0, 31) < 63);
    CHECK(red(0, 32) > 192);
    CHECK(red(1, 56) == 0);
    CHECK(red(2, 48) >= 253);
    CHECK(red(2, 56) == 0);
    constexpr int r11_step_in_unorm8 = 2;
    CHECK(std::abs(red(3, 31) - 64) <= r11_step_in_unorm8);
    CHECK(std::abs(red(3, 32) - 191) <= r11_step_in_unorm8);
}

TEST_CASE("NVN draw: a color clear honours the channel write mask", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    ClearColor(list, {1.0f, 1.0f, 1.0f, 1.0f}, 0x9);
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    rig.Run(std::move(list), {10});

    for (const auto& [x, y] : {std::pair{0u, 0u}, std::pair{31u, 17u}, std::pair{63u, 63u}}) {
        const auto texel = Texel(rig.readback, 0, x, y);
        INFO("texel " << x << "," << y);
        CHECK(Near(texel[0], 255));
        CHECK(Near(texel[1], 102));
        CHECK(Near(texel[2], 153));
        CHECK(Near(texel[3], 255));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: ClearTexture masks an unbound texture without changing draw state", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    std::vector<u64> list;
    SetTargets(list, {Target(11)});
    ClearColor(list, {0, 0, 0, 1});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 8, 8}));

    VC::ClearTexturePayload clear{.texture = {.serial = 10}};
    const std::array initial{0.2f, 0.4f, 0.6f, 0.8f};
    std::memcpy(clear.color, initial.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
    const std::array white{1.0f, 1.0f, 1.0f, 1.0f};
    std::memcpy(clear.color, white.data(), sizeof(clear.color));
    clear.region = {0, 0, 0, 8, 8, 1};
    Push(list, VC::Op::ClearTexture, clear, {}, 0);
    clear.region = {16, 8, 0, 16, 32, 1};
    Push(list, VC::Op::ClearTexture, clear, {}, 0x9);
    ClearColor(list, {0, 1, 0, 1});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    rig.Run(std::move(list), {10, 11});

    CHECK(Texel(rig.readback, 0, 16, 8) == std::array<u8, 4>{255, 102, 153, 255});
    CHECK(Texel(rig.readback, 0, 31, 39) == std::array<u8, 4>{255, 102, 153, 255});
    for (const auto& [x, y] : {std::pair{15u, 20u}, std::pair{32u, 20u}, std::pair{20u, 7u},
                               std::pair{20u, 40u}, std::pair{0u, 0u}, std::pair{63u, 63u}}) {
        CAPTURE(x, y);
        CHECK(Texel(rig.readback, 0, x, y) == std::array<u8, 4>{51, 102, 153, 204});
    }
    CHECK(Texel(rig.readback, 64 * 1024, 4, 4) == std::array<u8, 4>{0, 255, 0, 255});
    CHECK(Texel(rig.readback, 64 * 1024, 20, 20) == std::array<u8, 4>{0, 0, 0, 255});
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: integer ClearTexture masks a whole level", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    for (const bool is_signed : {false, true}) {
        CAPTURE(is_signed);
        Rig rig{*vulkan};
        rig.context.CreateTexture(MakeTexture(10, is_signed ? 0x28 : 0x27, 0));
        std::vector<u64> list;
        VC::ClearTexturePayload clear{
            .texture = {.serial = 10}, .is_integer = 1, .color = {11, 22, 33, 44}};
        Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
        std::fill_n(clear.color, 4, is_signed ? static_cast<u32>(-7) : 249u);
        Push(list, VC::Op::ClearTexture, clear, {}, 0x6);
        CopyToBuffer(list, 10, BUFFER_POOL_VA);
        rig.Run(std::move(list), {10});
        CHECK(Texel(rig.readback, 0, 0, 0) == std::array<u8, 4>{11, 249, 249, 44});
        CHECK(Texel(rig.readback, 0, 63, 63) == std::array<u8, 4>{11, 249, 249, 44});
        CHECK(rig.context.Stats().ops_failed == 0);
        CHECK(rig.context.Stats().ops_unsupported == 0);
    }
}

TEST_CASE("NVN draw: switching render targets keeps both images' contents", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {Target(11)});
    ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    rig.Run(std::move(list), {10, 11});
    const auto a = Texel(rig.readback, 0, 5, 5);
    const auto b = Texel(rig.readback, 64 * 1024, 5, 5);
    CHECK((Near(a[0], 255) && Near(a[2], 0)));
    CHECK((Near(b[0], 0) && Near(b[2], 255)));
    CHECK(rig.context.Stats().ops_failed == 0);
}

TEST_CASE("NVN draw: merged barriers leave the same pictures and buffers", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    constexpr const char* REQUESTS = "memory barriers recorded (ALL_COMMANDS, between replayed ops)";
    constexpr const char* FOLDED =
        "barrier merge: barrier requests folded into one still waiting for its next command (no "
        "command between them)";
    constexpr const char* EMITTED =
        "barrier merge: barrier commands recorded for waiting requests (each stands for one or "
        "more requests)";
    const std::array<u8, 16> update{9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    constexpr u64 UPDATE_AT = BUFFER_POOL_VA + 192 * 1024;
    constexpr u64 COPY_TO = BUFFER_POOL_VA + 192 * 1024 + 4096;
    std::vector<u8> first_result;
    u64 off_requests = 0;
    for (const u32 merge : {0u, 1u, 4u}) {
        INFO("merge mode " << merge);
        Rig rig{*vulkan, Vulkan::Nvn::ContextOptions{.barrier_merge = merge}};
        rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
        rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
        std::vector<u64> list;
        SetTargets(list, {Target(10)});
        ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
        ClearColor(list, {0.0f, 1.0f, 0.0f, 1.0f}, 0x2);
        Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{UPDATE_AT, 16},
             update);
        Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{0, 16}, update);
        SetTargets(list, {Target(11)});
        ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
        ClearColor(list, {1.0f, 0.0f, 1.0f, 1.0f}, 0x5);
        Push(list, VC::Op::CopyBufferToBuffer,
             VC::CopyBufferToBufferPayload{.src = UPDATE_AT, .dst = COPY_TO, .size = 16});
        CopyToBuffer(list, 10, BUFFER_POOL_VA);
        CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
        rig.Run(std::move(list), {10, 11});
        REQUIRE(rig.context.Stats().ops_failed == 0);

        const auto a = Texel(rig.readback, 0, 5, 5);
        const auto b = Texel(rig.readback, 64 * 1024, 5, 5);
        CHECK((Near(a[0], 255) && Near(a[1], 255) && Near(a[2], 0)));
        CHECK((Near(b[0], 255) && Near(b[1], 0) && Near(b[2], 255)));
        CHECK(std::memcmp(rig.readback + 192 * 1024 + 4096, update.data(), update.size()) == 0);

        const auto stat = [&](std::string_view reason) {
            std::vector<VC::SinkStat> rows;
            rig.context.CollectStats(rows);
            const auto it = std::ranges::find(rows, reason, &VC::SinkStat::reason);
            return it == rows.end() ? ~u64{0} : it->count;
        };
        const u64 requests = stat(REQUESTS);
        if (merge == 0) {
            first_result.assign(rig.readback, rig.readback + 1_MiB);
            off_requests = requests;
            CHECK(stat(FOLDED) == 0);
            CHECK(stat(EMITTED) == 0);
        } else {
            CHECK(std::memcmp(first_result.data(), rig.readback, first_result.size()) == 0);
            CHECK(requests <= off_requests);
            CHECK(stat(FOLDED) != ~u64{0});
            CHECK(stat(EMITTED) <= requests);
        }
    }
}

TEST_CASE("NVN draw: depth and partial stencil clears", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(20, 0x34, 0));
    rig.context.CreateTexture(MakeTexture(21, 0x31, 128 * 1024));
    std::vector<u64> list;
    SetTargets(list, {}, Target(20));
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.5f, 1, 0, 0});
    CopyToBuffer(list, 20, BUFFER_POOL_VA);
    SetTargets(list, {}, Target(21));
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.0f, 0, 0xAA, 0xFF});
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.0f, 0, 0x55, 0x0F});
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = BUFFER_POOL_VA + 64 * 1024;
    copy.texture = {.serial = 21, .level = 0, .layer = 0};
    copy.region = {0, 0, 0, TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
    rig.Run(std::move(list), {20, 21});

    float depth;
    std::memcpy(&depth, rig.readback + 100, sizeof(depth));
    CHECK(depth == 0.5f);
    const u8 stencil = rig.readback[64 * 1024 + 700];
    INFO("stencil " << int(stencil));
    CHECK(stencil == 0xA5);
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: inline uniform updates reach memory before later copies", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    std::vector<u8> data(256);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>(i * 5 + 1);
    }
    std::vector<u64> list;
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{BUFFER_POOL_VA + 4096, 256},
         data);
    Push(list, VC::Op::CopyBufferToBuffer,
         VC::CopyBufferToBufferPayload{.src = BUFFER_POOL_VA + 4096, .dst = BUFFER_POOL_VA + 8192,
                                       .size = 256});
    rig.Run(std::move(list), {});
    CHECK(std::memcmp(rig.readback + 8192, data.data(), data.size()) == 0);
    CHECK(rig.context.Stats().ops_failed == 0);
}

TEST_CASE("NVN draw: inline uniform updates of the same bytes keep the last one", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    const auto filled = [](size_t size, u8 seed) {
        std::vector<u8> bytes(size);
        for (size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<u8>(i * 3 + seed);
        }
        return bytes;
    };
    const std::vector<u8> first = filled(64, 1);
    const std::vector<u8> second = filled(64, 100);
    const std::vector<u8> part = filled(16, 200);
    constexpr u64 AT = BUFFER_POOL_VA + 4096;
    std::vector<u64> list;
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT, 64}, first);
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT, 64}, second);
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT + 8, 16}, part);
    Push(list, VC::Op::CopyBufferToBuffer,
         VC::CopyBufferToBufferPayload{.src = AT, .dst = BUFFER_POOL_VA + 8192, .size = 64});
    rig.Run(std::move(list), {});

    std::vector<u8> expected = second;
    std::memcpy(expected.data() + 8, part.data(), part.size());
    CHECK(std::memcmp(rig.readback + 8192, expected.data(), expected.size()) == 0);
    CHECK(rig.context.Stats().ops_failed == 0);
    const auto stat = [&](std::string_view reason) {
        std::vector<VC::SinkStat> rows;
        rig.context.CollectStats(rows);
        const auto it = std::ranges::find(rows, reason, &VC::SinkStat::reason);
        return it == rows.end() ? ~u64{0} : it->count;
    };
    CHECK(stat("inline_uniform_updates: rewritten whole by a later one (no copy)") == 1);
    CHECK(stat("inline_uniform_updates: transfer barriers between overlapping copies") == 1);
}

namespace {

constexpr u32 SLICES = 4;

VC::TextureDesc Make3DTexture(u64 serial, u64 pool_offset) {
    VC::TextureDesc desc = MakeTexture(serial, 0x25, pool_offset);
    desc.target = 2;
    desc.depth = SLICES;
    return desc;
}

VC::RenderTargetRef SliceTarget(u64 serial, u32 slice, u32 count = 1) {
    VC::RenderTargetRef ref{};
    ref.texture = {.serial = serial, .level = 0, .layer = slice};
    ref.view.set_layers = 1;
    ref.view.min_layer = static_cast<u16>(slice);
    ref.view.nlayers = static_cast<u16>(count);
    return ref;
}

void CopySliceToBuffer(std::vector<u64>& list, u64 texture, u32 slice, u64 buffer) {
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = buffer;
    copy.texture = {.serial = texture, .level = 0, .layer = 0};
    copy.region = {0, 0, static_cast<s32>(slice), TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
}

}

TEST_CASE("NVN draw: a masked ClearTexture covers every slice of a full 3D level", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(30, 0));
    std::vector<u64> list;
    VC::ClearTexturePayload clear{.texture = {.serial = 30}};
    Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
    const std::array white{1.0f, 1.0f, 1.0f, 1.0f};
    std::memcpy(clear.color, white.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearTexture, clear, {}, 0x5);
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 30, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {30});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CAPTURE(slice);
        CHECK(Texel(rig.readback, slice * 64 * 1024, 30, 30) == std::array<u8, 4>{255, 0, 255, 0});
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: slices of a 3D texture are render targets", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(30, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(30, 1)});
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(30, 2)});
    ClearColor(list, {0.0f, 1.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(30, 3, 1)});
    ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
    for (u32 slice = 1; slice <= 3; ++slice) {
        CopySliceToBuffer(list, 30, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {30});

    const auto s1 = Texel(rig.readback, 64 * 1024, 10, 10);
    const auto s2 = Texel(rig.readback, 2 * 64 * 1024, 10, 10);
    const auto s3 = Texel(rig.readback, 3 * 64 * 1024, 63, 63);
    CHECK((Near(s1[0], 255) && Near(s1[1], 0) && Near(s1[2], 0)));
    CHECK((Near(s2[0], 0) && Near(s2[1], 255) && Near(s2[2], 0)));
    CHECK((Near(s3[0], 0) && Near(s3[1], 0) && Near(s3[2], 255)));
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: a slice range of a 3D texture clears every slice of the range", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(31, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(31, 0, SLICES)});
    ClearColor(list, {0.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(31, 1, 2)});
    ClearColor(list, {1.0f, 1.0f, 0.0f, 1.0f});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 31, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {31});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        const auto texel = Texel(rig.readback, slice * 64 * 1024, 7, 7);
        INFO("slice " << slice);
        const bool in_range = slice == 1 || slice == 2;
        CHECK(Near(texel[0], in_range ? 255 : 0));
        CHECK(Near(texel[1], in_range ? 255 : 0));
        CHECK(Near(texel[2], 0));
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: a masked clear on a 3D texture slice only touches that slice", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(32, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(32, 0, SLICES)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    SetTargets(list, {SliceTarget(32, 2)});
    ClearColor(list, {1.0f, 1.0f, 1.0f, 1.0f}, 0x9);
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 32, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {32});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        const auto texel = Texel(rig.readback, slice * 64 * 1024, 30, 30);
        INFO("slice " << slice);
        CHECK(Near(texel[0], slice == 2 ? 255 : 51));
        CHECK(Near(texel[1], 102));
        CHECK(Near(texel[2], 153));
        CHECK(Near(texel[3], slice == 2 ? 255 : 204));
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: viewport and winding rules of the window origin", "[nvn]") {
    using Vulkan::Nvn::PresentFlipsY;
    using Vulkan::Nvn::ToVulkanViewport;
    using Vulkan::Nvn::ViewportRect;
    using Vulkan::Nvn::VulkanFrontFaceCcw;

    const ViewportRect full{0.0f, 0.0f, 1440.0f, 810.0f};
    for (const bool lower_left : {false, true}) {
        const ViewportRect v = ToVulkanViewport(full, lower_left);
        CHECK(v.x == 0.0f);
        CHECK(v.y == (lower_left ? 0.0f : 810.0f));
        CHECK(v.width == 1440.0f);
        CHECK(v.height == (lower_left ? 810.0f : -810.0f));
    }

    const ViewportRect sub{10.0f, 100.0f, 200.0f, 300.0f};
    const ViewportRect upper = ToVulkanViewport(sub, false);
    CHECK(upper.y == 400.0f);
    CHECK(upper.height == -300.0f);
    const ViewportRect lower = ToVulkanViewport(sub, true);
    CHECK(lower.y == 100.0f);
    CHECK(lower.height == 300.0f);

    const ViewportRect inverted = ToVulkanViewport(sub, false, true);
    CHECK(inverted.y == 100.0f);
    CHECK(inverted.height == 300.0f);

    CHECK(PresentFlipsY(0));
    CHECK_FALSE(PresentFlipsY(1));

    CHECK(VulkanFrontFaceCcw(true, false));
    CHECK_FALSE(VulkanFrontFaceCcw(false, false));
    CHECK_FALSE(VulkanFrontFaceCcw(true, true));
    CHECK(VulkanFrontFaceCcw(false, true));
    for (const bool lower_left : {false, true}) {
        const bool positive_height = ToVulkanViewport(full, lower_left).height > 0.0f;
        CHECK(positive_height == lower_left);
        const float sign = positive_height ? 1.0f : -1.0f;
        const float fb[3][2]{{0.0f, -sign}, {1.0f, -sign}, {0.0f, sign}};
        float area = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3;
            area += fb[i][0] * fb[j][1] - fb[j][0] * fb[i][1];
        }
        area *= -0.5f;
        CHECK((area > 0.0f) == VulkanFrontFaceCcw(true, positive_height));
    }
    CHECK_FALSE(VulkanFrontFaceCcw(true, false, true));
}

TEST_CASE("NVN draw: block views of compressed textures alias one level in blocks", "[nvn]") {
    using namespace Vulkan::Nvn;
    constexpr s32 BC4 = 0x49;
    constexpr s32 BC7 = 0x4D;
    constexpr s32 RGBA8 = 0x25;
    constexpr s32 RGBA16_UINT = 0x2C;
    constexpr s32 RGBA32_UINT = 0x2F;
    CHECK(IsBlockView(BC4, RGBA16_UINT));
    CHECK(IsBlockView(BC7, RGBA32_UINT));
    CHECK_FALSE(IsBlockView(BC4, RGBA8));
    CHECK_FALSE(IsBlockView(RGBA8, RGBA16_UINT));
    CHECK_FALSE(IsBlockView(BC4, BC4));

    const TextureLayoutDesc base{.target = static_cast<s32>(TexTarget::Dim2DArray),
                                 .format = BC4,
                                 .width = 1040,
                                 .height = 1040,
                                 .depth = 3,
                                 .levels = 9};
    const TextureLayout base_layout = ComputeTextureLayout(base);
    for (u32 layer = 0; layer < 3; ++layer) {
        for (u32 level = 0; level < 9; ++level) {
            INFO("layer " << layer << " level " << level);
            const auto alias = BlockViewAliasOf(base, RGBA16_UINT, level, layer);
            REQUIRE(alias.has_value());
            const u32 texels = (std::max)(1040u >> level, 1u);
            CHECK(alias->desc.width == (texels + 3) / 4);
            CHECK(alias->desc.height == (texels + 3) / 4);
            CHECK(alias->desc.levels == 1);
            CHECK(alias->desc.format == RGBA16_UINT);
            CHECK(alias->offset == layer * base_layout.layer_size + TextureLevelOffset(base, level));
            u32 base_h = 0, base_d = 0, alias_h = 0, alias_d = 0;
            TextureLevelTiles(base, level, base_h, base_d);
            TextureLevelTiles(alias->desc, 0, alias_h, alias_d);
            CHECK(alias_h == base_h);
            CHECK(TextureLevelGobs(alias->desc, 0) == TextureLevelGobs(base, level));
            const u64 next = level + 1 < 9 ? TextureLevelOffset(base, level + 1)
                                           : base_layout.layer_size;
            CHECK(ComputeTextureLayout(alias->desc).size <= next - TextureLevelOffset(base, level));
        }
    }
    CHECK_FALSE(BlockViewAliasOf(base, RGBA8, 0, 0).has_value());
    CHECK_FALSE(BlockViewAliasOf(base, RGBA16_UINT, 9, 0).has_value());
    CHECK_FALSE(BlockViewAliasOf(base, RGBA16_UINT, 0, 3).has_value());

    for (const u32 levels : {1u, 4u}) {
        const TextureLayoutDesc volume{.target = static_cast<s32>(TexTarget::Dim3D),
                                       .format = BC4,
                                       .width = 64,
                                       .height = 64,
                                       .depth = 64,
                                       .levels = levels};
        const TextureLayout volume_layout = ComputeTextureLayout(volume);
        REQUIRE(volume_layout.tile_d > 0);
        for (u32 level = 0; level < levels; ++level) {
            INFO("levels " << levels << " level " << level);
            const auto alias = BlockViewAliasOf(volume, RGBA16_UINT, level, 0);
            REQUIRE(alias.has_value());
            CHECK(alias->desc.target == static_cast<s32>(TexTarget::Dim3D));
            CHECK(alias->desc.width == (64u >> level) / 4);
            CHECK(alias->desc.height == (64u >> level) / 4);
            CHECK(alias->desc.depth == 64u >> level);
            CHECK(alias->desc.levels == 1);
            CHECK(alias->offset == TextureLevelOffset(volume, level));
            u32 base_h = 0, base_d = 0, alias_h = 0, alias_d = 0;
            TextureLevelTiles(volume, level, base_h, base_d);
            TextureLevelTiles(alias->desc, 0, alias_h, alias_d);
            CHECK(alias_h == base_h);
            CHECK(alias_d == base_d);
            CHECK(TextureLevelGobs(alias->desc, 0) == TextureLevelGobs(volume, level));
            const u64 next = level + 1 < levels ? TextureLevelOffset(volume, level + 1)
                                                : volume_layout.layer_size;
            CHECK(ComputeTextureLayout(alias->desc).size == next - TextureLevelOffset(volume, level));
        }
        CHECK_FALSE(BlockViewAliasOf(volume, RGBA16_UINT, 0, 1).has_value());
    }
    TextureLayoutDesc line = base;
    line.target = static_cast<s32>(TexTarget::Dim1D);
    CHECK_FALSE(BlockViewAliasOf(line, RGBA16_UINT, 0, 0).has_value());
}

namespace {

void ClearColorUint(std::vector<u64>& list, std::array<u32, 4> color) {
    VC::ClearColorPayload clear{};
    clear.index = 0;
    clear.mask = 0xF;
    clear.is_integer = 1;
    std::memcpy(clear.color, color.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearColor, clear);
}

VC::RenderTargetRef BlockTarget(u64 serial, u32 level, s32 view_format) {
    VC::RenderTargetRef ref = Target(serial);
    ref.texture.level = level;
    ref.view.set_format = 1;
    ref.view.format = static_cast<u16>(view_format);
    return ref;
}

std::array<u16, 4> Block(const u8* readback, u64 base, u32 index) {
    std::array<u16, 4> words{};
    std::memcpy(words.data(), readback + base + u64{index} * 8, sizeof(words));
    return words;
}

}

TEST_CASE("NVN draw: rendering through a block view writes the compressed texture's blocks",
          "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    if (!vulkan->device->IsOptimalBcnSupported()) {
        SKIP("the device has no native BC4 images to read the blocks of");
    }
    constexpr s32 BC4 = 0x49;
    constexpr s32 RGBA16_UINT = 0x2C;
    Rig rig{*vulkan};
    VC::TextureDesc bc4 = MakeTexture(20, BC4, 0);
    bc4.levels = 2;
    rig.context.CreateTexture(bc4);

    constexpr std::array<u32, 4> A{0x1111, 0x2222, 0x3333, 0x4444};
    constexpr std::array<u32, 4> B{0xA1B2, 0xC3D4, 0xE5F6, 0x0718};
    constexpr std::array<u32, 4> C{0x0F0E, 0x0D0C, 0x0B0A, 0x0908};
    std::vector<u64> list;
    SetTargets(list, {BlockTarget(20, 0, RGBA16_UINT)});
    ClearColorUint(list, A);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{4, 2, 4, 4}));
    ClearColorUint(list, B);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 8, 8}));
    SetTargets(list, {BlockTarget(20, 1, RGBA16_UINT)});
    ClearColorUint(list, C);
    for (const u32 level : {0u, 1u}) {
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA + level * 64 * 1024;
        copy.texture = {.serial = 20, .level = level, .layer = 0};
        const s32 size = static_cast<s32>(TEX_SIZE >> level);
        copy.region = {0, 0, 0, size, size, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
    }
    rig.Run(std::move(list), {20});

    const auto words = [](const std::array<u32, 4>& c) {
        return std::array<u16, 4>{static_cast<u16>(c[0]), static_cast<u16>(c[1]),
                                  static_cast<u16>(c[2]), static_cast<u16>(c[3])};
    };
    for (u32 y = 0; y < 16; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            INFO("level 0 block " << x << "," << y);
            const bool inside = x >= 4 && x < 8 && y >= 2 && y < 6;
            CHECK(Block(rig.readback, 0, y * 16 + x) == words(inside ? B : A));
        }
    }
    for (u32 index = 0; index < 64; ++index) {
        INFO("level 1 block " << index);
        CHECK(Block(rig.readback, 64 * 1024, index) == words(C));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: rendering through a block view of a 3D texture writes its slices' blocks",
          "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    if (!vulkan->device->IsOptimalBcnSupported()) {
        SKIP("the device has no native BC4 images to read the blocks of");
    }
    constexpr s32 BC4 = 0x49;
    constexpr s32 RGBA16_UINT = 0x2C;
    constexpr u32 DEPTH = 64;
    Rig rig{*vulkan};
    VC::TextureDesc bc4 = MakeTexture(21, BC4, 0);
    bc4.target = 2;
    bc4.depth = DEPTH;
    rig.context.CreateTexture(bc4);
    const auto block_target = [&](u32 slice, u32 count) {
        VC::RenderTargetRef ref = SliceTarget(21, slice, count);
        ref.view.set_format = 1;
        ref.view.format = static_cast<u16>(RGBA16_UINT);
        return ref;
    };

    constexpr std::array<u32, 4> Z{0x0101, 0x0202, 0x0303, 0x0404};
    constexpr std::array<u32, 4> A{0x1111, 0x2222, 0x3333, 0x4444};
    constexpr std::array<u32, 4> B{0xA1B2, 0xC3D4, 0xE5F6, 0x0718};
    constexpr std::array<u32, 4> C{0x0F0E, 0x0D0C, 0x0B0A, 0x0908};
    constexpr std::array<u32, 4> D{0x5A5A, 0x6B6B, 0x7C7C, 0x8D8D};
    constexpr std::array<u32, 4> E{0xFFFF, 0x0000, 0xFFFF, 0x0001};
    constexpr std::array<u32, 4> F{0x1234, 0x5678, 0x9ABC, 0xDEF0};
    std::vector<u64> list;
    SetTargets(list, {block_target(0, DEPTH)});
    ClearColorUint(list, Z);
    SetTargets(list, {block_target(0, 1)});
    ClearColorUint(list, A);
    SetTargets(list, {block_target(1, 1)});
    ClearColorUint(list, B);
    SetTargets(list, {block_target(33, 1)});
    ClearColorUint(list, C);
    SetTargets(list, {block_target(63, 1)});
    ClearColorUint(list, D);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{4, 2, 4, 4}));
    ClearColorUint(list, E);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 16, 16}));
    SetTargets(list, {block_target(40, 2)});
    ClearColorUint(list, F);
    constexpr std::array<u32, 8> SLICES_READ{0, 1, 2, 33, 40, 41, 42, 63};
    for (u32 i = 0; i < SLICES_READ.size(); ++i) {
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA + i * 4096;
        copy.texture = {.serial = 21, .level = 0, .layer = 0};
        copy.region = {0, 0, static_cast<s32>(SLICES_READ[i]), TEX_SIZE, TEX_SIZE, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
    }
    rig.Run(std::move(list), {21});

    const auto words = [](const std::array<u32, 4>& c) {
        return std::array<u16, 4>{static_cast<u16>(c[0]), static_cast<u16>(c[1]),
                                  static_cast<u16>(c[2]), static_cast<u16>(c[3])};
    };
    const std::array<std::array<u32, 4>, 8> expected{A, B, Z, C, F, F, Z, D};
    for (u32 i = 0; i < SLICES_READ.size(); ++i) {
        for (u32 y = 0; y < 16; ++y) {
            for (u32 x = 0; x < 16; ++x) {
                INFO("slice " << SLICES_READ[i] << " block " << x << "," << y);
                const bool scissored = SLICES_READ[i] == 63 && x >= 4 && x < 8 && y >= 2 && y < 6;
                CHECK(Block(rig.readback, i * 4096, y * 16 + x) ==
                      words(scissored ? E : expected[i]));
            }
        }
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

/// A big triangle whose corners come from a storage buffer: a position and two pairs of numbers
static VC::ProgramDesc SlopeVertexProgram(u64 serial) {
    using namespace AmpereExec;
    constexpr u32 storage = VC::StorageBufferBase(VC::ShaderStage::Vertex);
    // ALD of the vertex's number, AST of four components
    constexpr Inst number{{0x7321U | 4U << 16 | 255U << 24, 255U | 0x2fcU << 8, 0, Sched}};
    const auto store = [](u32 address, u32 from) {
        return Inst{{0x7322U | 255U << 24, from | address << 8, 255U | 3U << 10, Sched}};
    };
    std::vector<Inst> code{MovC0(2, storage), MovC0(3, storage + 4), number};
    for (u32 i = 0; i < 5; ++i) {
        code.push_back(Add(4, 4, 4));
    }
    code.push_back(Add(2, 2, 4));
    for (u32 i = 0; i < 8; ++i) {
        code.push_back(Ldg(8 + i, 2, i * 4));
    }
    code.insert(code.end(), {store(0x70, 8), store(0x80, 12), Exit});
    VtxShader::ProgramHeader header{};
    header.common0.sph_type.Assign(1);
    header.common0.shader_type.Assign(1);
    header.vtg.omap_systemb.raw = 0xF0;
    header.vtg.omap_generic_vector[0] = 0xF;
    VC::ProgramDesc program{.serial = serial, .stage_mask = 1};
    program.control[0].resize(0x100);
    program.code[0].resize(0x400);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(program.control[0].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, static_cast<u32>(VC::GraphicsHeaderBytes + code.size() * sizeof(code[0])));
    put(0x40, 0x400);
    put(0x44, 0x400);
    program.control[0][0x4c] = 24;
    std::memcpy(program.code[0].data(), &header, sizeof(header));
    std::memcpy(program.code[0].data() + VC::GraphicsHeaderBytes, code.data(),
                code.size() * sizeof(code[0]));
    return program;
}

/// Samples texture 0 at the first pair of numbers.
static VC::ProgramDesc SampleProgram(u64 serial) {
    using namespace AmpereExec;
    const auto input = [](u32 rd, u32 address) {
        return Inst{{0x7326U | rd << 16 | 255U << 24, 255U, address / 4 | 7U << 17, Sched}};
    };
    // The last one is TEX.LZ with the handle of the first texture.
    const std::array code{input(4, 0x80), input(5, 0x84),
                          Inst{{0x7b60U | 4U << 24, 255U | 8U << 8 | 2U << 22 | 1U << 29,
                                2U | 0xFU << 8 | 7U << 17 | 1U << 23, Sched}},
                          Exit};
    VtxShader::ProgramHeader header{};
    header.common0.sph_type.Assign(2);
    header.common0.shader_type.Assign(5);
    header.ps.imap_generic_vector[0].raw = 0xFF;
    header.ps.imap_systemb.raw = 0x30;
    header.ps.omap.target = 0xF;
    VC::ProgramDesc program{.serial = serial, .stage_mask = 2};
    program.control[1].resize(0x100);
    program.code[1].resize(0x400);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(program.control[1].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, static_cast<u32>(VC::GraphicsHeaderBytes + code.size() * sizeof(code[0])));
    put(0x40, 0x400);
    put(0x44, 0x400);
    program.control[1][0x4c] = 24;
    program.control[1][0x56] = 4;
    put(0x58, 8);
    std::memcpy(program.code[1].data(), &header, sizeof(header));
    std::memcpy(program.code[1].data() + VC::GraphicsHeaderBytes, code.data(),
                code.size() * sizeof(code[0]));
    return program;
}

/// Settings under which a device is made for NVN draws. Another one can lack commands they record.
struct NvnDeviceSettings {
    NvnDeviceSettings() {
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason({});
        Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
    }
    ~NvnDeviceSettings() {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
    }

    const bool switch2 = Settings::CurrentProgramIsSwitch2();
    const std::string fallback = Settings::GetNvnFallbackReason();
    const Settings::GraphicsPath path = Settings::values.graphics_path.GetValue();
};

/// Its images for a colour target can't be made at one of the two sizes.
struct RefusingVulkan : HeadlessVulkan {
    static constexpr s32 WIDTH = 64; ///< Of the target, for the guest
    static constexpr s32 HEIGHT = 384;

    RefusingVulkan() {
        auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(device->GetDispatchLoader());
        original = dispatch;
        refusals = 0;
        refused_scale = 2;
        refuses_unbacked = true;
        allowed = 0;
        create = [](VkDevice logical, const VkImageCreateInfo* info,
                    const VkAllocationCallbacks* callbacks, VkImage* image) {
            if (info->extent.width == refused_scale * WIDTH &&
                info->extent.height == refused_scale * HEIGHT &&
                (info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0 &&
                (refuses_unbacked || (info->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) == 0) &&
                allowed-- == 0) {
                allowed = 0;
                ++refusals;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }
            return original.vkCreateImage(logical, info, callbacks, image);
        };
        // The allocator gets it by its name, and calls this one for an image without memory.
        dispatch.vkCreateImage = create;
        dispatch.vkGetDeviceProcAddr = [](VkDevice logical, const char* name) {
            return std::string_view{name} == "vkCreateImage"
                       ? reinterpret_cast<PFN_vkVoidFunction>(create)
                       : original.vkGetDeviceProcAddr(logical, name);
        };
    }

    static inline Vulkan::vk::DeviceDispatch original;
    static inline PFN_vkCreateImage create;
    static inline std::atomic<u32> refusals;
    static inline std::atomic<u32> allowed;       ///< Images of those that are made first
    static inline std::atomic<u32> refused_scale; ///< Of the guest's size; 0 refuses none
    static inline std::atomic<bool> refuses_unbacked; ///< Or only the ones that need memory
};

TEST_CASE("NVN scaled: a target without a scaled image is drawn at the guest's size",
          "[nvn][refused_target]") {
    const NvnDeviceSettings settings;
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res2X);
    Settings::values.UpdateRescalingInfo(0);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    constexpr u64 COLOR = 10;
    constexpr u64 SAMPLER = 11;
    constexpr u64 VERTEX = 12;
    constexpr u64 FRAGMENT = 13;
    constexpr u64 CORNERS = 3_MiB;
    constexpr s32 WIDTH = RefusingVulkan::WIDTH;
    constexpr s32 HEIGHT = RefusingVulkan::HEIGHT;
    // Whether the target is already bound when a clear asks for its scaled image
    const bool bound = GENERATE(false, true);
    // Some devices can make an image without memory instead, and what's drawn there is lost.
    const bool refuses_unbacked = GENERATE(false, true);
    CAPTURE(bound, refuses_unbacked);
    RefusingVulkan vulkan;
    RefusingVulkan::refuses_unbacked = refuses_unbacked;
    FakeMemory memory;
    memory.Add(TEXTURE_POOL_VA, 4_MiB);
    u8* const buffer = memory.Add(BUFFER_POOL_VA, 4_MiB);
    Vulkan::Nvn::Context context{*vulkan.device, vulkan.submit_mutex, nullptr, {}};
    context.SetGuestMemory(&memory);
    context.CreatePool({.serial = 1,
                        .guest_address = TEXTURE_POOL_VA,
                        .size = 4_MiB,
                        .flags = POOL_CPU_NO_ACCESS});
    context.CreatePool(
        {.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 4_MiB, .flags = POOL_CPU_CACHED});
    VC::TextureDesc desc = MakeTexture(COLOR, 0x25, 0);
    desc.width = WIDTH;
    desc.height = HEIGHT;
    context.CreateTexture(desc);
    VC::SamplerDesc sampler{};
    sampler.wrap_s = sampler.wrap_t = sampler.wrap_r = 7;
    sampler.serial = SAMPLER;
    context.CreateSampler(sampler);
    context.CreateProgram(SlopeVertexProgram(VERTEX));
    context.CreateProgram(SampleProgram(FRAGMENT));
    // All of the target, with the left and the right of what it samples exchanged
    const std::array<float, 24> corners{-1, -1, 0.5f, 1, 1,  0, 0, 0, //
                                        3,  -1, 0.5f, 1, -1, 0, 0, 0, //
                                        -1, 3,  0.5f, 1, 1,  2, 0, 0};
    std::memcpy(buffer + CORNERS, corners.data(), sizeof(corners));
    u64 seq = 0;
    for (u32 frame = 0; frame < 3; ++frame) {
        CAPTURE(frame);
        std::vector<u64> list;
        SetTargets(list, {}); // The same ones again would change nothing.
        Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
             Bytes(VC::ScissorRect{0, 0, WIDTH, HEIGHT}));
        Push(list, VC::Op::SetViewports, VC::SetViewportsPayload{0, 1},
             Bytes(VC::ViewportRect{0, 0, static_cast<f32>(WIDTH), static_cast<f32>(HEIGHT)}));
        if (bound) {
            SetTargets(list, {Target(COLOR)});
        }
        VC::ClearTexturePayload clear{.texture = {.serial = COLOR}};
        Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
        const std::array white{1.0f, 1.0f, 1.0f, 1.0f};
        std::memcpy(clear.color, white.data(), sizeof(clear.color));
        clear.region = {0, 0, 0, WIDTH / 2, HEIGHT, 1};
        Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
        // The draw samples the target that it draws to.
        SetTargets(list, {Target(COLOR)});
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{VERTEX, 1});
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{FRAGMENT, 2});
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
             Bytes(u64{1} | 1ULL << 20));
        Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
             Bytes(VC::BufferRange{BUFFER_POOL_VA + CORNERS, 256}));
        Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 4, .count = 3, .instance_count = 1});
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA;
        copy.texture = {.serial = COLOR, .level = 0, .layer = 0};
        copy.region = {0, 0, 0, WIDTH, HEIGHT, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
        PushEnd(list);
        auto submission =
            MakeSubmission(++seq, std::move(list), {2, COLOR, SAMPLER, VERTEX, FRAGMENT});
        submission.texture_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, COLOR})};
        submission.sampler_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SAMPLER})};
        context.Submit(std::move(submission));
        context.Present({.seq = ++seq});
        REQUIRE(context.Wait(seq, 20s));
        s32 wrong = 0;
        for (s32 i = 0; i < WIDTH * HEIGHT; ++i) {
            wrong += buffer[i * 4] != (i % WIDTH < WIDTH / 2 ? 0 : 255);
        }
        CHECK(wrong == 0);
    }
    CHECK(RefusingVulkan::refusals != 0);
    CHECK(context.Stats().ops_failed == 0);
    CHECK(context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN scaled: a target is drawn when only its scaled image is left",
          "[nvn][refused_target]") {
    const auto previous = Settings::values.resolution_setup.GetValue();
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res2X);
    Settings::values.UpdateRescalingInfo(0);
    SCOPE_EXIT {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    constexpr u64 COLOR = 10;
    constexpr u64 OTHER = 11;
    constexpr s32 WIDTH = RefusingVulkan::WIDTH;
    constexpr s32 HEIGHT = RefusingVulkan::HEIGHT;
    RefusingVulkan vulkan;
    RefusingVulkan::refused_scale = 0;
    FakeMemory memory;
    memory.Add(TEXTURE_POOL_VA, 4_MiB);
    memory.Add(BUFFER_POOL_VA, 1_MiB);
    Vulkan::Nvn::Context context{*vulkan.device, vulkan.submit_mutex, nullptr, {}};
    context.SetGuestMemory(&memory);
    context.CreatePool({.serial = 1,
                        .guest_address = TEXTURE_POOL_VA,
                        .size = 4_MiB,
                        .flags = POOL_CPU_NO_ACCESS});
    context.CreatePool(
        {.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 1_MiB, .flags = POOL_CPU_CACHED});
    for (const u64 serial : {COLOR, OTHER}) {
        VC::TextureDesc desc = MakeTexture(serial, 0x25, (serial - COLOR) * 1_MiB);
        desc.width = WIDTH;
        desc.height = HEIGHT;
        context.CreateTexture(desc);
    }
    u64 seq = 0;
    std::vector<u64> list;
    const auto run = [&] {
        PushEnd(list);
        context.Submit(MakeSubmission(++seq, std::exchange(list, {}), {2, COLOR, OTHER}));
        context.Present({.seq = ++seq});
        REQUIRE(context.Wait(seq, 20s));
    };
    // Its picture could only be seen in a present: anything else that reads it asks for the
    // guest's image. So this counts the passes, and gives how many were scaled.
    const auto clear = [&](std::vector<VC::RenderTargetRef> targets) {
        const auto scaled_passes = [&] {
            std::vector<VC::SinkStat> rows;
            context.CollectStats(rows);
            const auto row = std::ranges::find_if(rows, [](const VC::SinkStat& stat) {
                return stat.reason.find("passes drawn at the scaled size") != std::string::npos;
            });
            return row != rows.end() ? row->count : 0;
        };
        const u64 before = scaled_passes();
        SetTargets(list, {}); // The same ones again would change nothing.
        SetTargets(list, std::move(targets));
        Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
             Bytes(VC::ScissorRect{0, 0, WIDTH, HEIGHT}));
        ClearColor(list, {1, 0, 0, 1});
        run();
        return scaled_passes() - before;
    };

    REQUIRE(clear({Target(COLOR)}) == 1);
    // It only gets the guest's image when it's read.
    RefusingVulkan::refused_scale = 1;
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = BUFFER_POOL_VA;
    copy.texture = {.serial = COLOR, .level = 0, .layer = 0};
    copy.region = {0, 0, 0, WIDTH, HEIGHT, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
    run();
    REQUIRE(RefusingVulkan::refusals != 0);
    RefusingVulkan::refused_scale = 0;
    CHECK(clear({Target(COLOR)}) == 1);
    // A set where each target lacks another image isn't drawn.
    RefusingVulkan::refused_scale = 2;
    const u32 before = RefusingVulkan::refusals;
    CHECK(clear({Target(COLOR), Target(OTHER)}) == 0);
    CHECK(RefusingVulkan::refusals != before);
    RefusingVulkan::refused_scale = 0;
    CHECK(clear({Target(COLOR)}) == 1);
    CHECK(clear({Target(OTHER)}) == 0);
}

/// A depth can only change size on a device that blits it.
static bool ScalesDepth(const HeadlessVulkan& vulkan) {
    return vulkan.device->IsFormatSupported(
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT,
        Vulkan::FormatType::Optimal);
}

/// A depth is drawn, and then the colour where the depth is the same.
class DepthScene {
public:
    static constexpr u64 COLOR = 10;
    static constexpr u64 LEVELS = 11; ///< A colour with levels, which isn't scaled
    static constexpr u64 DEPTH = 12;
    static constexpr u64 COPY = 13;
    static constexpr u64 OTHER = 14;
    static constexpr u64 THIRD = 15;
    static constexpr u64 LAYERED = 16; ///< Two layers
    static constexpr u64 MASKED = 17;  ///< With a stencil
    static constexpr u64 FIRST_PART = 30;
    static constexpr u64 SECOND = 29; ///< Another colour
    static constexpr u64 PARTS = 9;
    static constexpr u64 FIRST_NEW = FIRST_PART + PARTS; ///< More colours
    static constexpr u64 NEW = 8;
    static constexpr s32 WIDTH = RefusingVulkan::WIDTH;
    static constexpr s32 HEIGHT = RefusingVulkan::HEIGHT;
    static constexpr s32 HALF = HEIGHT / 2;
    static constexpr u32 NONE = 0;
    static constexpr u32 NEVER = 1;
    static constexpr u32 LESS = 2;
    static constexpr u32 EQUAL = 3;
    static constexpr u32 LESS_OR_EQUAL = 4;
    static constexpr u32 ALWAYS = 8;

    explicit DepthScene(HeadlessVulkan& vulkan)
        : context{*vulkan.device, vulkan.submit_mutex, nullptr, {}} {
        memory.Add(TEXTURE_POOL_VA, 48_MiB);
        memory.Add(BRIEF_POOL_VA, 1_MiB);
        buffer = memory.Add(BUFFER_POOL_VA, 4_MiB);
        context.SetGuestMemory(&memory);
        context.CreatePool({.serial = 2,
                            .guest_address = BUFFER_POOL_VA,
                            .size = 4_MiB,
                            .flags = POOL_CPU_CACHED});
        VC::SamplerDesc sampler{};
        sampler.wrap_s = sampler.wrap_t = sampler.wrap_r = 7;
        sampler.serial = SAMPLER;
        context.CreateSampler(sampler);
        context.CreateProgram(SlopeVertexProgram(VERTEX));
        context.CreateProgram(SampleProgram(FRAGMENT));
        // Two slopes over the whole target, the second one in front
        for (u32 i = 0; i < 2; ++i) {
            const float nearer = static_cast<float>(i) * 0.1f;
            const std::array<float, 24> words{-1, -1, 0.2f - nearer, 1, 0, 0, 0, 0, //
                                              3,  -1, 0.9f - nearer, 1, 2, 0, 0, 0, //
                                              -1, 3,  0.7f - nearer, 1, 0, 2, 0, 0};
            std::memcpy(buffer + CORNERS + i * 256, words.data(), sizeof(words));
        }
        // A condition: that two numbers are equal, with another one between them
        constexpr std::array<u64, 3> numbers{1, 0, 2};
        std::memcpy(buffer + CONDITION, numbers.data(), sizeof(numbers));
        CreateTextures();
    }

    /// New textures, and enough empty frames to forget which draws were left out. The pipelines
    /// stay, as making them again takes most of the time where the CPU draws.
    void Restart() {
        for (u32 frame = 0; frame < 6; ++frame) {
            context.Present({.seq = ++seq});
            ++presents;
        }
        REQUIRE(context.Wait(seq, 20s));
        for (const u64 serial : textures) {
            context.Destroy(serial);
        }
        if (brief != 0) {
            context.Destroy(brief);
        }
        context.Destroy(pool);
        ++pool;
        CreateTextures();
    }

    /// A new depth in memory of its own. The one before is destroyed with its pool.
    u64 BriefDepth() {
        if (brief != 0) {
            context.Destroy(brief + 1);
            context.Destroy(brief);
            std::erase(textures, brief + 1);
        }
        brief = next_brief;
        next_brief += 2;
        context.CreatePool({.serial = brief,
                            .guest_address = BRIEF_POOL_VA,
                            .size = 1_MiB,
                            .flags = POOL_CPU_NO_ACCESS});
        VC::TextureDesc desc = MakeTexture(brief + 1, 0x34, 0);
        desc.width = WIDTH;
        desc.height = HEIGHT;
        desc.pool_serial = brief;
        context.CreateTexture(desc);
        textures.push_back(brief + 1);
        return brief + 1;
    }

    /// Runs a frame, and returns how many pixels were coloured.
    s32 Frame(const std::function<void()>& draw, bool clears_color) {
        list.clear();
        if (std::exchange(first_frame, false)) {
            Targets({SOURCE}, 0);
            Rect(0, 64);
            ClearColor(list, {1, 0, 0, 1});
        }
        Rect(0, HEIGHT);
        if (clears_color) {
            Targets({COLOR}, 0);
            ClearColor(list, {0, 0, 1, 1});
        }
        Push(list, VC::Op::SetViewports, VC::SetViewportsPayload{0, 1},
             Bytes(VC::ViewportRect{0, 0, static_cast<f32>(WIDTH), static_cast<f32>(HEIGHT)}));
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{VERTEX, 1});
        const u64 scaled_before = Stat("passes drawn at the scaled size");
        const u64 passes_before = Stat("render_pass_breaks");
        draw();
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA;
        copy.texture = {.serial = COLOR, .level = 0, .layer = 0};
        copy.region = {0, 0, 0, WIDTH, HEIGHT, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
        PushEnd(list);
        std::vector<u64> kept{2, SAMPLER, VERTEX, FRAGMENT};
        kept.insert(kept.end(), textures.begin(), textures.end());
        auto submission = MakeSubmission(++seq, list, std::move(kept));
        submission.texture_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SOURCE})};
        submission.sampler_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SAMPLER})};
        context.Submit(std::move(submission));
        context.Present({.seq = ++seq});
        ++presents;
        if (waits) {
            // The present has arrived, and what's before it still waits.
            const auto limit = std::chrono::steady_clock::now() + 4s;
            while (context.Stats().presents < presents &&
                   std::chrono::steady_clock::now() < limit) {
                std::this_thread::sleep_for(1ms);
            }
            context.NotifyEventCpu(BUFFER_POOL_VA + EVENT, VC::EventCpuChange::Write,
                                   static_cast<u32>(seq));
            waits = false;
        }
        REQUIRE(context.Wait(seq, 20s));
        scaled_passes = Stat("passes drawn at the scaled size") - scaled_before;
        passes = Stat("render_pass_breaks") - passes_before;
        s32 drawn = 0;
        for (s32 i = 0; i < WIDTH * HEIGHT; ++i) {
            drawn += buffer[i * 4] > 250 && buffer[i * 4 + 2] < 5;
        }
        return drawn;
    }

    void Targets(std::initializer_list<u64> colors, u64 depth, std::optional<u32> layer = {}) {
        std::vector<VC::RenderTargetRef> refs;
        for (const u64 color : colors) {
            refs.push_back(Target(color));
        }
        if (depth == 0) {
            SetTargets(list, refs);
            return;
        }
        VC::RenderTargetRef target = Target(depth);
        if (layer) {
            target.texture.layer = *layer;
            target.view.set_layers = 1;
            target.view.nlayers = 1;
        }
        SetTargets(list, refs, target);
    }
    void Rect(s32 y, s32 height) {
        Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
             Bytes(VC::ScissorRect{0, y, WIDTH, height}));
    }
    void ClearColorTarget() {
        ClearColor(list, {0, 0, 1, 1});
    }
    void ClearDepth() {
        Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{1.0f, 1, 0, 0xFF});
    }
    /// All of it, but no clear covers it.
    void ClearDepthInHalves() {
        Rect(0, HALF);
        ClearDepth();
        Rect(HALF, HALF);
        ClearDepth();
        Rect(0, HEIGHT);
    }
    void ClearStencil() {
        Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0, 0, 0, 0xFF});
    }
    /// The rest of the frame isn't recorded until its present has arrived.
    void WaitForPresent() {
        waits = true;
        Push(list, VC::Op::WaitEvent,
             VC::WaitEventPayload{BUFFER_POOL_VA + EVENT, VC::EVENT_WAIT_EQUAL,
                                  static_cast<u32>(seq + 2)});
    }
    void ClearDepthLeftOut() {
        Push(list, VC::Op::SetRenderCondition,
             VC::SetRenderConditionPayload{0, 0, BUFFER_POOL_VA + CONDITION});
        ClearDepth();
        Push(list, VC::Op::SetRenderCondition, VC::SetRenderConditionPayload{1, 0, 0});
    }
    /// Without a fragment program
    void Draw(u32 func, bool write, bool nearer = false) {
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{0, 2});
        Record(MakeState(func, write), nearer);
    }
    void DrawDepth(std::initializer_list<u64> colors, u64 depth) {
        Targets(colors, depth);
        ClearDepth();
        Draw(LESS, true);
    }
    void Shade(u32 func, bool nearer = false) {
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{FRAGMENT, 2});
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
             Bytes(u64{1} | 1ULL << 20));
        Record(MakeState(func, false), nearer);
    }
    /// The colour where the depth is the same: twice, for the first one can change the pass
    void ShadeEqual(std::initializer_list<u64> colors, u64 depth) {
        Targets(colors, depth);
        Shade(EQUAL);
        Shade(EQUAL);
    }
    /// Marks the stencil where the depth is the same, and then colours what's marked.
    void ShadeMarked() {
        constexpr u32 increment = 4;
        constexpr u32 not_equal = 6;
        constexpr u32 keep = VideoCommon::Nvn::STATE_STENCIL_OP_KEEP;
        const u64 marks = State::WithStencilTestEnable(MakeState(EQUAL, false), 1);
        Targets({}, MASKED);
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{0, 2});
        Record(State::WithStencilOps(marks, FACES, keep, keep, increment), false);
        const u64 marked = State::WithStencilTestEnable(MakeState(NONE, false), 1);
        Targets({COLOR}, MASKED);
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{FRAGMENT, 2});
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
             Bytes(u64{1} | 1ULL << 20));
        Record(State::WithStencilFunc(marked, FACES, not_equal), false);
    }
    void Copy(u64 from, u64 to, s32 y = 0, s32 height = HEIGHT) {
        VC::CopyTextureToTexturePayload copy{};
        copy.src = {.serial = from, .level = 0, .layer = 0};
        copy.dst = {.serial = to, .level = 0, .layer = 0};
        copy.src_region = copy.dst_region = {0, y, 0, WIDTH, height, 1};
        Push(list, VC::Op::CopyTextureToTexture, copy);
    }
    /// The last quarter of one over the first half of another
    void Stretch(u64 from, u64 to) {
        VC::CopyTextureToTexturePayload copy{};
        copy.src = {.serial = from, .level = 0, .layer = 0};
        copy.dst = {.serial = to, .level = 0, .layer = 0};
        copy.src_region = {0, HEIGHT - HALF / 2, 0, WIDTH, HALF / 2, 1};
        copy.dst_region = {0, 0, 0, WIDTH, HALF, 1};
        Push(list, VC::Op::CopyTextureToTexture, copy);
    }

    u64 scaled_passes{}; ///< Of the last frame
    u64 passes{};
    [[nodiscard]] auto Stats() const {
        return context.Stats();
    }

private:
    using State = VideoCommon::Nvn::DepthStencilState;
    static constexpr u32 FACES =
        VideoCommon::Nvn::STATE_FACE_FRONT | VideoCommon::Nvn::STATE_FACE_BACK;
    static constexpr u64 SOURCE = 18;
    static constexpr u64 SAMPLER = 19;
    static constexpr u64 VERTEX = 20;
    static constexpr u64 FRAGMENT = 21;
    static constexpr u64 BRIEF_POOL_VA = TEXTURE_POOL_VA + 64_MiB;
    static constexpr u64 CORNERS = 3_MiB;
    static constexpr u64 CONDITION = CORNERS + 1024;
    static constexpr u64 EVENT = CORNERS + 2048;

    void CreateTextures() {
        textures.clear();
        brief = 0;
        first_frame = true;
        context.CreatePool({.serial = pool,
                            .guest_address = TEXTURE_POOL_VA,
                            .size = 48_MiB,
                            .flags = POOL_CPU_NO_ACCESS});
        const auto create = [&](u64 serial, s32 format, s32 width, s32 height, s32 levels) {
            VC::TextureDesc desc = MakeTexture(serial, format, (serial - COLOR) * 1_MiB);
            desc.width = width;
            desc.height = height;
            desc.levels = levels;
            desc.pool_serial = pool;
            if (serial == LAYERED) {
                desc.target = static_cast<s32>(Vulkan::Nvn::TexTarget::Dim2DArray);
                desc.depth = 2;
            }
            context.CreateTexture(desc);
            textures.push_back(serial);
        };
        create(COLOR, 0x25, WIDTH, HEIGHT, 1);
        create(LEVELS, 0x25, WIDTH, HEIGHT, 3);
        for (const u64 serial : {DEPTH, COPY, OTHER, THIRD, LAYERED}) {
            create(serial, 0x34, WIDTH, HEIGHT, 1);
        }
        create(MASKED, 0x36, WIDTH, HEIGHT, 1);
        for (u64 part = 0; part < PARTS; ++part) {
            create(FIRST_PART + part, 0x34, WIDTH, HEIGHT, 1);
        }
        create(SECOND, 0x25, WIDTH, HEIGHT, 1);
        for (u64 color = 0; color < NEW; ++color) {
            create(FIRST_NEW + color, 0x25, WIDTH, HEIGHT, 1);
        }
        create(SOURCE, 0x25, 64, 64, 1); // Too small to be scaled
    }
    static u64 MakeState(u32 func, bool write) {
        u64 state = State::WithDepthTestEnable(State::Defaults(), func != NONE);
        if (func != NONE) {
            state = State::WithDepthFunc(state, func);
        }
        return State::WithDepthWriteEnable(state, write);
    }
    void Record(u64 state, bool nearer) {
        Push(list, VC::Op::BindState,
             VC::BindStatePayload{static_cast<u32>(VC::StateKind::DepthStencil), 8}, Bytes(state));
        Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
             Bytes(VC::BufferRange{BUFFER_POOL_VA + CORNERS + (nearer ? 256 : 0), 256}));
        Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 4, .count = 3, .instance_count = 1});
    }
    u64 Stat(std::string_view name) const {
        std::vector<VC::SinkStat> rows;
        context.CollectStats(rows);
        const auto row = std::ranges::find_if(rows, [&](const VC::SinkStat& stat) {
            return stat.reason.find(name) != std::string::npos;
        });
        return row != rows.end() ? row->count : 0;
    }

    FakeMemory memory;
    u8* buffer{};
    Vulkan::Nvn::Context context;
    std::vector<u64> list;
    std::vector<u64> textures;
    u64 pool = 100; ///< Of the textures: a new one has none of the images of the one before
    u64 seq{};
    u64 presents{};
    bool first_frame{};
    u64 brief{}; ///< The pool of that depth
    u64 next_brief = 0x10000;
    bool waits{};
};

struct DepthCase {
    static constexpr u32 FIRST = 100;
    static constexpr int ANY = -1;

    std::string_view name;
    void (*draw)(DepthScene& scene, u32 frame);
    /// The passes of the last frame that are scaled. The clear of the colour is one.
    int scaled_passes = 3;
    /// One frame of so many can be wrong, from the first on: nothing says yet that a target that
    /// isn't scaled will need the depth.
    u32 wrong_every = 0;
    u32 frames = 3;
    s32 pixels = DepthScene::WIDTH * DepthScene::HEIGHT;
    bool clears_color = true;
    /// All passes of the last frame
    int passes = ANY;
    u32 unchecked_frames = 0; ///< The first ones, that can be wrong
};

TEST_CASE("NVN scaled draws find the depth that an earlier pass left", "[nvn][depth_size]") {
    const NvnDeviceSettings settings;
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    HeadlessVulkan vulkan;
    if (!ScalesDepth(vulkan)) {
        SKIP("the device can't scale a depth image");
    }
    using Scene = DepthScene;
    constexpr u64 COLOR = Scene::COLOR;
    constexpr u64 LEVELS = Scene::LEVELS;
    constexpr u64 DEPTH = Scene::DEPTH;
    constexpr u64 COPY = Scene::COPY;
    constexpr u64 OTHER = Scene::OTHER;
    constexpr u64 THIRD = Scene::THIRD;
    constexpr u64 LAYERED = Scene::LAYERED;
    constexpr u64 MASKED = Scene::MASKED;
    constexpr s32 HEIGHT = Scene::HEIGHT;
    constexpr s32 HALF = Scene::HALF;
    constexpr s32 HALF_PIXELS = Scene::WIDTH * HALF;
    constexpr u32 FIRST = DepthCase::FIRST;
    constexpr int ANY = DepthCase::ANY;
    const std::vector<DepthCase> cases{
        {"the depth is drawn alone",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.ShadeEqual({COLOR}, DEPTH);
         }},
        {"before any colour of its size: alone, it isn't scaled until then",
         [](Scene& s, u32 frame) {
             if (frame != 0) {
                 s.Targets({COLOR}, 0);
                 s.ClearColorTarget();
             }
             s.DrawDepth({}, DEPTH);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 3, Scene::WIDTH * HEIGHT, false},
        {"the same, after a draw in the pass that doesn't use the depth",
         [](Scene& s, u32 frame) {
             if (frame != 0) {
                 s.Targets({COLOR}, 0);
                 s.ClearColorTarget();
             }
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR}, DEPTH);
             s.Rect(0, HALF);
             s.Shade(Scene::NONE);
             s.Rect(HALF, HALF);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 3, Scene::WIDTH * HEIGHT, false},
        {"with less or equal",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR}, DEPTH);
             s.Shade(Scene::LESS_OR_EQUAL);
         }},
        {"shaded with a target that isn't scaled",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.ShadeEqual({COLOR, LEVELS}, DEPTH);
         },
         1, FIRST},
        {"the same, for what's in front: that doesn't need the size",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Shade(Scene::LESS, true);
         },
         2},
        {"the same, with less or equal",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Shade(Scene::LESS_OR_EQUAL, true);
         },
         2},
        {"drawn with a target that isn't scaled, in the first frames",
         [](Scene& s, u32 frame) {
             if (frame < 3) {
                 s.DrawDepth({LEVELS}, DEPTH);
             } else {
                 s.DrawDepth({}, DEPTH);
             }
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 9},
        {"a pass that isn't scaled tests the depth in between",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, false);
             s.ShadeEqual({COLOR}, DEPTH);
         }},
        {"the same, with less or equal",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, false);
             s.Targets({COLOR}, DEPTH);
             s.Shade(Scene::LESS_OR_EQUAL);
         }},
        {"such a pass clears a half, which is then shaded",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, false);
             s.Rect(0, HALF);
             s.ClearDepth();
             s.Rect(0, HEIGHT);
             s.Targets({COLOR}, DEPTH);
             s.Shade(Scene::LESS);
         },
         3, 0, 3, HALF_PIXELS},
        {"or the other half is",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, false);
             s.Rect(0, HALF);
             s.ClearDepth();
             s.Rect(0, HEIGHT);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST, 3, HALF_PIXELS},
        {"a clear under a condition isn't done. Whether it takes a pass is up to the device",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, DEPTH);
             s.Targets({COLOR}, DEPTH);
             s.ClearDepthLeftOut();
             s.ShadeEqual({COLOR}, DEPTH);
         },
         ANY},
        {"a depth cleared in halves, and shaded with a target that isn't scaled",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepthInHalves();
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR, LEVELS}, DEPTH);
         },
         ANY, FIRST},
        {"a depth cleared in halves, and drawn with that target in the first frames",
         [](Scene& s, u32 frame) {
             if (frame < 3) {
                 s.Targets({LEVELS}, DEPTH);
             } else {
                 s.Targets({}, DEPTH);
             }
             s.ClearDepthInHalves();
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 13},
        {"such a depth, and that target is only there once it's shaded",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepthInHalves();
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR}, DEPTH);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, true, true);
         }},
        {"one half is drawn alone, and the other with that target",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.Rect(0, HALF);
             s.Draw(Scene::LESS, true);
             s.Targets({LEVELS}, DEPTH);
             s.Rect(HALF, HALF);
             s.Draw(Scene::LESS, true);
             s.Rect(0, HEIGHT);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST},
        {"that target shades one half, and then the other one is drawn",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.Rect(0, HALF);
             s.Draw(Scene::LESS, true);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.Targets({}, DEPTH);
             s.Rect(HALF, HALF);
             s.Draw(Scene::LESS, true);
             s.Rect(0, HEIGHT);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1},
        {"that target shades the depth in one frame of six",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame % 6 == 0) {
                 s.ShadeEqual({COLOR, LEVELS}, DEPTH);
             } else {
                 s.ShadeEqual({COLOR}, DEPTH);
             }
         },
         3, 6, 12},
        {"cleared in halves with that target in every frame, and then drawn without it",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, DEPTH);
             s.ClearDepthInHalves();
             s.Targets({}, DEPTH);
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR}, DEPTH);
         }},
        {"only the stencil is cleared with it",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, MASKED);
             s.ClearStencil();
             s.Targets({}, MASKED);
             s.Draw(Scene::ALWAYS, true);
             s.ShadeEqual({COLOR}, MASKED);
         },
         ANY},
        {"a half is drawn with it, and the frame's present arrives before the rest is recorded",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.Targets({LEVELS}, DEPTH);
             s.Rect(0, HALF);
             s.Draw(Scene::LESS, true);
             s.WaitForPresent();
             s.Targets({}, DEPTH);
             s.Rect(HALF, HALF);
             s.Draw(Scene::LESS, true);
             s.Rect(0, HEIGHT);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         2, FIRST, 6},
        {"that target shades the depth, and another one is drawn without it before its shading",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.ShadeEqual({COLOR, LEVELS}, DEPTH);
             s.Targets({COLOR}, DEPTH);
             s.Shade(Scene::NONE);
             s.Shade(Scene::EQUAL);
         },
         1, FIRST, 3, Scene::WIDTH * HEIGHT, true, 4},
        {"the same targets stay bound from one frame to the next",
         [](Scene& s, u32 frame) {
             s.Targets({COLOR}, DEPTH);
             s.ClearColorTarget();
             s.ClearDepth();
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR}, DEPTH);
             if (frame < 3) {
                 s.DrawDepth({LEVELS}, DEPTH);
                 s.ShadeEqual({COLOR, LEVELS}, DEPTH);
             }
         },
         1, 0, 13, Scene::WIDTH * HEIGHT, false},
        {"the same targets are set again before each draw",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, DEPTH);
             for (u32 i = 0; i < 6; ++i) {
                 s.Targets({COLOR}, DEPTH);
                 s.Shade(Scene::EQUAL);
             }
         },
         1, 0, 3, Scene::WIDTH * HEIGHT, true, 3},
        {"only the stencil is written where the depth is the same",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, MASKED);
             s.ShadeMarked();
         },
         ANY},
        {"the other layer is cleared with that target",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, LAYERED, 0);
             s.ClearDepth();
             s.Draw(Scene::LESS, true);
             s.Targets({LEVELS}, LAYERED, 1);
             s.ClearDepth();
             s.Targets({COLOR}, LAYERED, 0);
             s.Shade(Scene::EQUAL);
         },
         1},
        {"only that clear has that target",
         [](Scene& s, u32) {
             s.Targets({}, LAYERED, 0);
             s.ClearDepth();
             s.Draw(Scene::LESS, true);
             s.Targets({LEVELS}, LAYERED, 1);
             s.ClearDepth();
             s.Targets({COLOR}, LAYERED, 0);
             s.Shade(Scene::EQUAL);
         },
         1, FIRST},
        {"the other layer is cleared alone",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, LAYERED, 0);
             s.ClearDepth();
             s.Draw(Scene::LESS, true);
             s.Targets({}, LAYERED, 1);
             s.ClearDepth();
             s.Targets({COLOR}, LAYERED, 0);
             s.Shade(Scene::EQUAL);
         },
         ANY},
        {"drawn with that target, cleared, and drawn again without it",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, DEPTH);
             s.DrawDepth({}, DEPTH);
             s.ShadeEqual({COLOR}, DEPTH);
         }},
        {"the clear is of all layers, but the colour has only one",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, LAYERED, 1);
             s.ClearDepth();
             s.Draw(Scene::LESS, true);
             s.Targets({LEVELS}, LAYERED);
             s.ClearDepth();
             s.Targets({COLOR}, LAYERED, 1);
             s.Shade(Scene::EQUAL);
         },
         1},
        {"a copy of a depth drawn with that target",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, DEPTH);
             s.Copy(DEPTH, COPY);
             s.ShadeEqual({COLOR}, COPY);
         },
         1},
        {"the same, after a scaled pass that tests the depth and finds nothing",
         [](Scene& s, u32) {
             s.DrawDepth({LEVELS}, DEPTH);
             s.Targets({COLOR}, DEPTH);
             s.Draw(Scene::NEVER, false);
             s.Copy(DEPTH, COPY);
             s.ShadeEqual({COLOR}, COPY);
         },
         ANY},
        {"a copy that's shaded with that target",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Copy(DEPTH, COPY);
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         1, FIRST},
        {"a copy of a copy of a copy",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Copy(DEPTH, COPY);
             s.Copy(COPY, OTHER);
             s.Copy(OTHER, THIRD);
             s.ShadeEqual({COLOR, LEVELS}, THIRD);
         },
         1, FIRST},
        {"a copy of a half of two depths",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.Copy(OTHER, COPY, HALF, HALF);
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         1, FIRST},
        {"a copy of parts of nine depths",
         [](Scene& s, u32) {
             constexpr s32 ROWS = 40;
             for (u64 part = 0; part < Scene::PARTS; ++part) {
                 s.DrawDepth({}, Scene::FIRST_PART + part);
             }
             for (u64 part = 0; part < Scene::PARTS; ++part) {
                 const s32 row = static_cast<s32>(part) * ROWS;
                 const bool last = part + 1 == Scene::PARTS;
                 s.Copy(Scene::FIRST_PART + part, COPY, row, last ? HEIGHT - row : ROWS);
             }
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         1, FIRST, 4},
        {"a half, copied from a depth that was shaded with that target in the first frames",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame < 3) {
                 s.Targets({COLOR, LEVELS}, DEPTH);
                 s.Draw(Scene::EQUAL, false);
             }
             s.DrawDepth({}, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         4, 0, 13},
        {"or copied to one",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame < 3) {
                 s.DrawDepth({}, COPY);
                 s.Targets({COLOR, LEVELS}, COPY);
                 s.Draw(Scene::EQUAL, false);
             }
             s.DrawDepth({}, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         4, FIRST, 13},
        {"a half, copied from a depth that's shaded with that target in every frame",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Rect(HALF, HALF);
             s.ShadeEqual({COLOR, LEVELS}, DEPTH);
             s.Rect(0, HEIGHT);
             s.DrawDepth({}, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.Rect(0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         1, FIRST},
        {"a half, copied from another depth over one that was shaded with that target",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(OTHER, DEPTH, 0, HALF);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST, 5},
        {"the same through a whole copy",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(OTHER, COPY);
             s.Copy(COPY, DEPTH, 0, HALF);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST, 5},
        {"the same through two",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(OTHER, COPY);
             s.Copy(COPY, THIRD);
             s.Copy(THIRD, DEPTH, 0, HALF);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST, 5},
        {"the same, and the other depth has a half of that one",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(DEPTH, OTHER, HALF, HALF);
             s.Copy(OTHER, COPY);
             s.Copy(COPY, DEPTH, 0, HALF);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         1, FIRST, 5},
        {"a half of one that was shaded with that target, copied over a copy of another depth",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({COLOR, LEVELS}, DEPTH);
             s.Draw(Scene::EQUAL, false);
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, OTHER);
             s.Copy(OTHER, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         1, FIRST, 5},
        {"a copy of a copy that's cleared before the shading",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Copy(DEPTH, COPY);
             s.Copy(COPY, OTHER);
             s.Targets({}, COPY);
             s.ClearDepth();
             s.ShadeEqual({COLOR, LEVELS}, OTHER);
         },
         ANY, FIRST, 5},
        {"a copy of a copy that has another depth before the shading",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.DrawDepth({}, THIRD);
             s.Copy(DEPTH, COPY);
             s.Copy(COPY, OTHER);
             s.Copy(THIRD, COPY);
             s.ShadeEqual({COLOR, LEVELS}, OTHER);
         },
         2, FIRST, 5},
        {"a copy of a copy that's destroyed before the shading",
         [](Scene& s, u32 frame) {
             const u64 brief = s.BriefDepth();
             if (frame != 0) {
                 s.ShadeEqual({COLOR, LEVELS}, OTHER);
             }
             s.DrawDepth({}, DEPTH);
             s.Copy(DEPTH, brief);
             s.Copy(brief, OTHER);
             if (frame == 0) {
                 s.ShadeEqual({COLOR, LEVELS}, OTHER);
             }
         },
         1, 0, 6, Scene::WIDTH * HEIGHT, true, ANY, 2},
        {"a depth stays scaled if only the first frame copied it over one that's shaded so",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame == 0) {
                 s.Copy(DEPTH, COPY, 0, HALF);
             }
             s.DrawDepth({}, OTHER);
             s.Targets({COLOR, LEVELS}, OTHER);
             s.Draw(Scene::EQUAL, false);
             s.Copy(OTHER, COPY, HALF, HALF);
             s.Targets({COLOR, LEVELS}, COPY);
             s.Draw(Scene::EQUAL, false);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 10},
        {"the same through a copy that's copied on in every frame",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame == 0) {
                 s.Copy(DEPTH, COPY);
             }
             s.DrawDepth({}, OTHER);
             s.Copy(COPY, OTHER, 0, HALF);
             s.Targets({COLOR, LEVELS}, OTHER);
             s.Draw(Scene::EQUAL, false);
             s.ShadeEqual({COLOR}, DEPTH);
         },
         3, 0, 10},
        {"a depth that's drawn and copied in every twelfth frame, and the copy shaded in all",
         [](Scene& s, u32 frame) {
             if (frame % 12 == 0) {
                 s.DrawDepth({}, DEPTH);
                 s.Copy(DEPTH, COPY);
             }
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         ANY, 0, 30, Scene::WIDTH * HEIGHT, true, ANY, 12},
        {"a copy that's shaded after its depth is drawn again, and before that's copied",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame == 0) {
                 s.Copy(DEPTH, COPY);
             }
             s.ShadeEqual({COLOR, LEVELS}, COPY);
             s.Copy(DEPTH, COPY);
         },
         ANY, 0, 12, Scene::WIDTH * HEIGHT, true, ANY, 2},
        {"a depth that's drawn again after a clear, and a copy of what it had was shaded between",
         [](Scene& s, u32 frame) {
             if (frame == 0) {
                 s.DrawDepth({}, DEPTH);
                 s.Copy(DEPTH, COPY);
             }
             if (frame < 9) {
                 s.ShadeEqual({COLOR}, COPY);
             } else if (frame == 9) {
                 s.Targets({}, DEPTH);
                 s.ClearDepth();
                 s.ShadeEqual({COLOR, LEVELS}, COPY);
             } else {
                 s.DrawDepth({}, DEPTH);
                 s.ShadeEqual({COLOR}, DEPTH);
             }
         },
         3, 0, 11, Scene::WIDTH * HEIGHT, true, ANY, 10},
        {"a copy of what the first frame drew, cleared in halves, is drawn and shaded",
         [](Scene& s, u32 frame) {
             s.Targets({}, DEPTH);
             s.ClearDepthInHalves();
             if (frame == 0) {
                 s.Draw(Scene::LESS, true);
             }
             s.Copy(DEPTH, COPY);
             s.Targets({}, COPY);
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         ANY, FIRST},
        {"a half of a cleared depth, copied over one drawn with that target",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.DrawDepth({LEVELS}, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         ANY, 0, 3, HALF_PIXELS},
        {"a half of a depth cleared with that target, copied over a scaled one",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, DEPTH);
             s.ClearDepth();
             s.DrawDepth({}, COPY);
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         3, 0, 3, HALF_PIXELS},
        {"a half of a depth drawn and cleared, copied over one that the first frame shaded",
         [](Scene& s, u32 frame) {
             if (frame == 0) {
                 s.DrawDepth({}, COPY);
             } else {
                 s.DrawDepth({}, DEPTH);
                 s.ClearDepth();
                 s.Copy(DEPTH, COPY, 0, HALF);
             }
             s.Rect(0, HALF);
             if (frame != 0) {
                 s.Targets({}, COPY);
                 s.Draw(Scene::LESS, true);
             }
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         ANY, FIRST, 2, HALF_PIXELS},
        {"a half is drawn over a cleared depth with that target, and the scaled image has it too",
         [](Scene& s, u32) {
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.Rect(0, HALF);
             s.Targets({LEVELS}, DEPTH);
             s.Draw(Scene::LESS, true, true);
             s.Rect(0, HEIGHT);
             s.Targets({COLOR}, DEPTH);
             s.Shade(Scene::LESS); // Behind what was drawn
         },
         ANY, 0, 3, HALF_PIXELS},
        {"a quarter of a depth cleared with that target, stretched over a half of a scaled one",
         [](Scene& s, u32) {
             s.Targets({LEVELS}, DEPTH);
             s.ClearDepth();
             s.Targets({}, COPY);
             s.ClearDepth();
             s.Draw(Scene::LESS, true, true);
             s.Stretch(DEPTH, COPY);
             s.Targets({COLOR}, COPY);
             s.Shade(Scene::LESS); // Only in front of what was cleared
         },
         ANY, 0, 3, HALF_PIXELS},
        {"a half of a drawn depth, copied over what the first frame drew with that target",
         [](Scene& s, u32 frame) {
             s.DrawDepth({}, DEPTH);
             if (frame == 0) {
                 s.Targets({LEVELS}, COPY);
                 s.ClearDepth();
                 s.Draw(Scene::LESS, true, true);
             }
             s.Copy(DEPTH, COPY, 0, HALF);
             s.ShadeEqual({COLOR}, COPY);
         },
         3, FIRST, 13, HALF_PIXELS},
        {"a half of a depth drawn and cleared, copied over an old one, is drawn and shaded",
         [](Scene& s, u32) {
             s.DrawDepth({}, DEPTH);
             s.Targets({}, 0);
             s.Targets({}, DEPTH);
             s.ClearDepth();
             s.Copy(DEPTH, COPY, 0, HALF);
             s.Rect(0, HALF);
             s.Targets({}, COPY);
             s.Draw(Scene::LESS, true);
             s.ShadeEqual({COLOR, LEVELS}, COPY);
         },
         ANY, FIRST, 3, HALF_PIXELS},
    };
    for (const bool scaled : {false, true}) {
        Settings::values.resolution_setup.SetValue(scaled ? Settings::ResolutionSetup::Res2X
                                                          : Settings::ResolutionSetup::Res1X);
        Settings::values.UpdateRescalingInfo(0);
        const auto shared = std::make_unique<Scene>(vulkan);
        for (const DepthCase& test : cases) {
            // Which sizes a colour had is never forgotten.
            const auto alone = test.clears_color ? nullptr : std::make_unique<Scene>(vulkan);
            Scene* const scene = alone ? alone.get() : shared.get();
            scene->Restart();
            const auto before = scene->Stats();
            for (u32 frame = 0; frame < test.frames; ++frame) {
                CAPTURE(scaled, test.name, frame);
                const s32 drawn =
                    scene->Frame([&] { test.draw(*scene, frame); }, test.clears_color);
                if (!scaled || (frame >= test.unchecked_frames &&
                                (test.wrong_every == 0 || frame % test.wrong_every != 0))) {
                    CHECK(drawn == test.pixels);
                }
            }
            CAPTURE(scaled, test.name);
            if (scaled && test.scaled_passes != DepthCase::ANY) {
                CHECK(scene->scaled_passes == static_cast<u64>(test.scaled_passes));
            }
            if (scaled && test.passes != DepthCase::ANY) {
                CHECK(scene->passes == static_cast<u64>(test.passes));
            }
            CHECK(scene->Stats().ops_failed == before.ops_failed);
            CHECK(scene->Stats().ops_unsupported == before.ops_unsupported);
        }
    }
}

TEST_CASE("NVN scaled draws find the depth when their colour has no scaled image",
          "[nvn][depth_size]") {
    const NvnDeviceSettings settings;
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    RefusingVulkan vulkan;
    if (!ScalesDepth(vulkan)) {
        SKIP("the device can't scale a depth image");
    }
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res2X);
    Settings::values.UpdateRescalingInfo(0);
    const auto shades = [](DepthScene& scene) {
        scene.DrawDepth({}, DepthScene::DEPTH);
        scene.Targets({DepthScene::COLOR}, DepthScene::DEPTH);
        // Only one: a second draw would see that the pass isn't scaled.
        scene.Shade(DepthScene::EQUAL);
    };
    constexpr s32 ALL = DepthScene::WIDTH * DepthScene::HEIGHT;
    SECTION("In every frame") {
        const auto scene = std::make_unique<DepthScene>(vulkan);
        for (u32 frame = 0; frame < 9; ++frame) {
            CAPTURE(frame);
            const s32 drawn = scene->Frame([&] { shades(*scene); }, true);
            CHECK((frame == 0 || drawn == ALL));
        }
        CHECK(scene->Stats().ops_unsupported == 0);
    }
    SECTION("In every frame, each time for another target") {
        const auto scene = std::make_unique<DepthScene>(vulkan);
        RefusingVulkan::allowed = 1;
        for (u32 frame = 0; frame < DepthScene::NEW; ++frame) {
            CAPTURE(frame);
            const u64 color = DepthScene::FIRST_NEW + frame;
            const s32 drawn = scene->Frame(
                [&] {
                    // The depth is scaled once a colour of its size is.
                    scene->Targets({DepthScene::SECOND}, 0);
                    scene->ClearColorTarget();
                    scene->DrawDepth({}, DepthScene::DEPTH);
                    scene->Targets({color}, DepthScene::DEPTH);
                    scene->ClearColorTarget();
                    scene->Shade(DepthScene::EQUAL);
                    scene->Copy(color, DepthScene::COLOR);
                },
                false);
            CHECK((frame == 0 || drawn == ALL));
        }
        CHECK(RefusingVulkan::refusals >= DepthScene::NEW);
    }
    SECTION("From the frame after the one that found out") {
        const auto scene = std::make_unique<DepthScene>(vulkan);
        RefusingVulkan::allowed = 1;
        for (u32 frame = 0; frame < 2; ++frame) {
            CAPTURE(frame);
            const s32 drawn = scene->Frame(
                [&] {
                    // The depth is scaled once a colour of its size is.
                    scene->Targets({DepthScene::SECOND}, 0);
                    scene->ClearColorTarget();
                    shades(*scene);
                },
                false);
            CHECK((frame == 0 || drawn == ALL));
        }
    }
    CHECK(RefusingVulkan::refusals != 0);
}

TEST_CASE("NVN: a depth knows the last ones that parts of it were copied from",
          "[nvn][depth_size]") {
    using Vulkan::Nvn::Storage;
    using Vulkan::Nvn::Rescale::DrawnSize;
    const auto make = [] {
        auto depth = std::make_shared<Storage>();
        depth->NoteDrawnDepth(DrawnSize::Scaled, 1);
        return depth;
    };
    const std::shared_ptr<Storage> target = make();
    std::vector<std::shared_ptr<Storage>> sources;
    for (size_t i = 0; i < Storage::MAX_DEPTH_SOURCES + 2; ++i) {
        sources.push_back(make());
    }
    // Hours of copies of the same ones
    for (u32 i = 0; i < 1000; ++i) {
        target->NoteDepthCopy(*sources[i % 2], false, true, 1);
    }
    CHECK(target->depth_copied_from.size() == 2);
    for (const auto& source : sources) {
        target->NoteDepthCopy(*source, false, true, 1);
    }
    CHECK(target->depth_copied_from.size() == Storage::MAX_DEPTH_SOURCES);
    target->NoteUnscaledShading(5);
    for (size_t i = 0; i < sources.size(); ++i) {
        CAPTURE(i);
        CHECK(sources[i]->unscaled_shading_frame == (i < 2 ? 0 : 5));
    }
    // What was destroyed makes room, also when its memory is used again.
    sources.clear();
    const std::shared_ptr<Storage> last = make();
    target->NoteDepthCopy(*last, false, true, 2);
    CHECK(target->depth_copied_from.size() == 1);
    // Two that are copied to each other
    last->NoteDepthCopy(*target, false, true, 1);
    target->NoteUnscaledShading(6);
    CHECK(last->unscaled_shading_frame == 6);
    // A whole copy replaces what was there.
    const std::shared_ptr<Storage> whole = make();
    target->NoteDepthCopy(*whole, true, true, 1);
    target->NoteUnscaledShading(7);
    CHECK(whole->unscaled_shading_frame == 7);
    CHECK(last->unscaled_shading_frame == 6);
}

TEST_CASE("NVN: a depth keeps the newest copies when it takes over those of another",
          "[nvn][depth_size]") {
    using Vulkan::Nvn::Storage;
    using Vulkan::Nvn::Rescale::DrawnSize;
    constexpr size_t LIMIT = Storage::MAX_DEPTH_SOURCES;
    const auto target = std::make_shared<Storage>();
    const auto between = std::make_shared<Storage>();
    // The target has parts of the first ones from frame 20, and the other depth has parts of the
    // rest from frame 10.
    std::vector<std::shared_ptr<Storage>> sources;
    for (size_t i = 0; i < LIMIT + 4; ++i) {
        sources.push_back(std::make_shared<Storage>());
        const bool own = i < LIMIT - 2;
        (own ? target : between)->NoteDepthCopy(*sources[i], false, true, own ? 20 : 10);
    }
    const auto marked = [&](u64 frame) {
        std::vector<size_t> result;
        for (size_t i = 0; i < sources.size(); ++i) {
            if (sources[i]->unscaled_shading_frame == frame) {
                result.push_back(i);
            }
        }
        return result;
    };
    const auto range = [](size_t first, size_t last) {
        std::vector<size_t> result;
        for (size_t i = first; i < last; ++i) {
            result.push_back(i);
        }
        return result;
    };
    SECTION("The oldest go, though they came last") {
        target->NoteDepthCopy(*between, false, true, 21);
        CHECK(target->depth_copied_from.size() == LIMIT);
        target->NoteUnscaledShading(21);
        CHECK(between->unscaled_shading_frame == 21);
        // One place is left for the newest of the older ones.
        std::vector<size_t> expected = range(0, LIMIT - 2);
        expected.push_back(LIMIT + 3);
        CHECK(marked(21) == expected);
    }
    SECTION("Those that have something else by now take up no place") {
        for (size_t i = 0; i < LIMIT - 2; ++i) {
            sources[i]->NoteDrawnDepth(DrawnSize::Scaled, 30);
        }
        target->NoteDepthCopy(*between, false, true, 30);
        CHECK(target->depth_copied_from.size() == 7);
        target->NoteUnscaledShading(30);
        CHECK(between->unscaled_shading_frame == 30);
        CHECK(marked(30) == range(LIMIT - 2, LIMIT + 4));
    }
}

TEST_CASE("NVN: a depth that was copied follows the copy while that's recent or all it has",
          "[nvn][depth_size]") {
    using Vulkan::Nvn::Storage;
    using Vulkan::Nvn::Rescale::DrawnSize;
    const bool whole = GENERATE(true, false);
    CAPTURE(whole);
    const auto source = std::make_shared<Storage>();
    const auto copy = std::make_shared<Storage>();
    source->NoteDrawnDepth(DrawnSize::Scaled, 1);
    copy->NoteDepthCopy(*source, whole, true, 10);
    copy->NoteUnscaledShading(20);
    CHECK(source->unscaled_shading_frame == 20);
    SECTION("It's drawn again") {
        source->NoteDrawnDepth(DrawnSize::Scaled, 21);
        copy->NoteUnscaledShading(21);
        CHECK(source->unscaled_shading_frame == 20);
        // The next copy will have what's drawn now.
        copy->NoteDepthCopy(*source, whole, true, 21);
        source->NoteDrawnDepth(DrawnSize::Scaled, 22);
        copy->NoteUnscaledShading(22);
        CHECK(source->unscaled_shading_frame == 22);
    }
    SECTION("Another is copied to it, which was drawn before") {
        const auto other = std::make_shared<Storage>();
        other->NoteDrawnDepth(DrawnSize::Scaled, 1);
        source->NoteDepthCopy(*other, whole, true, 21);
        copy->NoteUnscaledShading(22);
        CHECK(source->unscaled_shading_frame == 20);
        CHECK(other->unscaled_shading_frame <= 20);
    }
}

TEST_CASE("NVN: a depth doesn't follow a copy for what it got after that, also in the same frame",
          "[nvn][depth_size]") {
    using Vulkan::Nvn::Storage;
    using Vulkan::Nvn::Rescale::DrawnSize;
    const bool whole = GENERATE(true, false);
    const bool through_another = GENERATE(false, true);
    const bool drawn_again = GENERATE(false, true);
    CAPTURE(whole, through_another, drawn_again);
    const auto source = std::make_shared<Storage>();
    const auto between = std::make_shared<Storage>();
    const auto copy = std::make_shared<Storage>();
    source->NoteDrawnDepth(DrawnSize::Scaled, 10);
    if (through_another) {
        between->NoteDepthCopy(*source, whole, true, 10);
    } else {
        copy->NoteDepthCopy(*source, whole, true, 10);
    }
    if (drawn_again) {
        source->NoteDrawnDepth(DrawnSize::Scaled, 10);
    }
    if (through_another) {
        // This has what the source had at first.
        copy->NoteDepthCopy(*between, whole, true, 10);
    }
    copy->NoteUnscaledShading(11);
    CHECK(source->unscaled_shading_frame == 11);
    copy->NoteUnscaledShading(15);
    CHECK(source->unscaled_shading_frame == (drawn_again ? 11 : 15));
    // The same copy once more has what was drawn last.
    copy->NoteDepthCopy(*source, whole, true, 15);
    copy->NoteUnscaledShading(30);
    CHECK(source->unscaled_shading_frame == 30);
}

TEST_CASE("NVN: a depth with a part of another is drawn at its size, like all that they came from",
          "[nvn][depth_size]") {
    using Vulkan::Nvn::Storage;
    using Vulkan::Nvn::Rescale::DrawnSize;
    std::array<std::shared_ptr<Storage>, 5> depths;
    for (auto& depth : depths) {
        depth = std::make_shared<Storage>();
    }
    const auto copy = [&](size_t from, size_t to, bool whole, u64 frame) {
        depths[to]->NoteDepthCopy(*depths[from], whole, true, frame);
    };
    const auto frames = [&] {
        std::array<u64, 5> result{};
        std::ranges::transform(depths, result.begin(), &Storage::unscaled_shading_frame);
        return result;
    };
    // The first one is whole in the second, and that in the third.
    copy(0, 1, true, 9);
    copy(1, 2, true, 9);
    CHECK(frames() == std::array<u64, 5>{0, 0, 0, 0, 0});
    SECTION("Parts") {
        // A part of the third goes over one that was shaded at the guest's size.
        depths[3]->NoteUnscaledShading(9);
        copy(2, 3, false, 9);
        CHECK(frames() == std::array<u64, 5>{9, 9, 9, 9, 0});
        // What was found later stays.
        depths[3]->NoteUnscaledShading(8);
        CHECK(frames() == std::array<u64, 5>{9, 9, 9, 9, 0});
        // Back to the first one, and a part of another one over the third
        copy(3, 0, false, 9);
        copy(4, 2, false, 9);
        CHECK(frames() == std::array<u64, 5>{9, 9, 9, 9, 9});
        // The second one has nothing of what came to the first after its own copy.
        depths[1]->NoteUnscaledShading(12);
        CHECK(frames() == std::array<u64, 5>{12, 12, 9, 9, 9});
        // Nothing is left of the old one under a whole copy.
        depths[4] = std::make_shared<Storage>();
        copy(4, 3, true, 12);
        CHECK(frames() == std::array<u64, 5>{12, 12, 9, 9, 0});
    }
    SECTION("The one in between has something else") {
        copy(4, 1, true, 9);
        depths[2]->NoteUnscaledShading(9);
        CHECK(frames() == std::array<u64, 5>{9, 9, 9, 0, 0});
    }
    SECTION("It's gone") {
        depths[1] = std::make_shared<Storage>();
        depths[2]->NoteUnscaledShading(9);
        CHECK(frames() == std::array<u64, 5>{9, 0, 9, 0, 0});
    }
    SECTION("Long ago") {
        // Only the second one still has what was copied.
        depths[0]->NoteDrawnDepth(DrawnSize::Scaled, 100);
        depths[2]->NoteUnscaledShading(100);
        CHECK(frames() == std::array<u64, 5>{0, 100, 100, 0, 0});
        // It doesn't get any newer for being copied on.
        copy(1, 3, true, 100);
        depths[3]->NoteUnscaledShading(100);
        CHECK(frames() == std::array<u64, 5>{0, 100, 100, 100, 0});
        // That's of the last copy, also if what comes through another one is older.
        copy(0, 2, false, 100);
        copy(1, 2, false, 100);
        depths[2]->NoteUnscaledShading(101);
        CHECK(frames() == std::array<u64, 5>{101, 101, 101, 100, 0});
    }
}

TEST_CASE("NVN scaled draws find the depth in passes picked at random", "[nvn][depth_size]") {
    const NvnDeviceSettings settings;
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res2X);
    Settings::values.UpdateRescalingInfo(0);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    HeadlessVulkan vulkan;
    if (!ScalesDepth(vulkan)) {
        SKIP("the device can't scale a depth image");
    }
    FakeMemory memory;
    memory.Add(TEXTURE_POOL_VA, 16_MiB);
    u8* const buffer = memory.Add(BUFFER_POOL_VA, 4_MiB);
    Vulkan::Nvn::Context context{*vulkan.device, vulkan.submit_mutex, nullptr, {}};
    context.SetGuestMemory(&memory);
    context.CreatePool({.serial = 1,
                        .guest_address = TEXTURE_POOL_VA,
                        .size = 16_MiB,
                        .flags = POOL_CPU_NO_ACCESS});
    context.CreatePool(
        {.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 4_MiB, .flags = POOL_CPU_CACHED});
    constexpr u64 COLOR = 10;
    constexpr u64 DEPTH = 11;
    constexpr u64 LEVELS = 12;
    constexpr u64 SAMPLER = 13;
    constexpr u64 VERTEX = 14;
    constexpr u64 FRAGMENT = 15;
    constexpr u64 COPY = 16;
    constexpr u64 SOURCES = 17;
    constexpr u64 SECOND_COPY = 30;
    constexpr u32 SLOPES = 4;
    constexpr std::array DEPTHS{DEPTH, COPY, SECOND_COPY};
    constexpr s32 WIDTH = 256;
    constexpr s32 HEIGHT = 384;
    const auto create = [&](u64 serial, s32 format, s32 width, s32 height, u64 offset, s32 levels) {
        VC::TextureDesc desc = MakeTexture(serial, format, offset);
        desc.width = width;
        desc.height = height;
        desc.levels = levels;
        context.CreateTexture(desc);
    };
    create(COLOR, 0x25, WIDTH, HEIGHT, 0, 1);
    create(DEPTH, 0x34, WIDTH, HEIGHT, 4_MiB, 1);
    create(COPY, 0x34, WIDTH, HEIGHT, 6_MiB, 1);
    create(LEVELS, 0x25, WIDTH, HEIGHT, 10_MiB, 3);
    create(SECOND_COPY, 0x34, WIDTH, HEIGHT, 12_MiB, 1);
    std::vector<u64> kept{2, COLOR, DEPTH, COPY, SECOND_COPY, LEVELS, SAMPLER, VERTEX, FRAGMENT};
    std::vector<u64> ids{0};
    for (u32 i = 0; i < SLOPES; ++i) {
        create(SOURCES + i, 0x25, 64, 64, 8_MiB + i * 256_KiB, 1);
        kept.push_back(SOURCES + i);
        ids.push_back(SOURCES + i);
    }
    VC::SamplerDesc sampler{};
    sampler.wrap_s = sampler.wrap_t = sampler.wrap_r = 7;
    sampler.serial = SAMPLER;
    context.CreateSampler(sampler);
    context.CreateProgram(SlopeVertexProgram(VERTEX));
    context.CreateProgram(SampleProgram(FRAGMENT));
    constexpr u64 CORNERS = 3_MiB;
    for (u32 i = 0; i < SLOPES; ++i) {
        // Each one is in front of the one before, and they never meet.
        const float z = 0.05f * static_cast<float>(i);
        const std::array<float, 24> words{-1, -1, 0.3f - z, 1, 0, 0, 0, 0, //
                                          3,  -1, 0.9f - z, 1, 2, 0, 0, 0, //
                                          -1, 3,  0.7f - z, 1, 0, 2, 0, 0};
        std::memcpy(buffer + CORNERS + i * 256, words.data(), sizeof(words));
    }
    struct Pass {
        bool copy;     ///< Of one of the depths to another, instead of a draw
        u32 over;      ///< Which depth. Only the first one is cleared at the start.
        bool colors;   ///< Or only the depth
        bool unscaled; ///< With another target that isn't scaled
        u32 slope;
        u32 func;
        bool write;
        u32 part;      ///< All, or one of the halves
        u32 clear;     ///< The same, of the depth after the draw. From 3 on: nothing
        u32 condition; ///< Of that clear: none, or whether it's done
        u32 from{};    ///< Of a copy
        u32 to{};
    };
    constexpr u32 LESS = 2;
    constexpr u32 EQUAL = 3;
    constexpr u32 LESS_OR_EQUAL = 4;
    // Two numbers that are compared, with another one between them: equal in the first three
    constexpr u32 LEFT_OUT = 2;
    constexpr u64 CONDITIONS = CORNERS + 64_KiB;
    const std::array<u64, 6> counters{1, 0, 1, 1, 0, 2};
    std::memcpy(buffer + CONDITIONS, counters.data(), sizeof(counters));
    u64 seq = 0;
    u32 equal_draws = 0;
    for (u32 seed = 1; seed <= 60; ++seed) {
        std::mt19937 random{seed};
        const auto pick = [&](u32 count) { return static_cast<u32>(random() % count); };
        std::vector<Pass> passes;
        u32 last_slope = 0;
        for (u32 count = 3 + pick(6); count != 0; --count) {
            const bool colors = pick(2) != 0;
            const u32 func =
                !colors ? LESS : std::array{LESS, EQUAL, EQUAL, LESS_OR_EQUAL}[pick(4)];
            // Often what was drawn last, so that a depth has something to be found
            const u32 slope = func == EQUAL && pick(3) != 0 ? last_slope : pick(SLOPES);
            passes.push_back({pick(4) == 0, pick(3), colors, pick(3) == 0, slope, func,
                              !colors || (func != EQUAL && pick(2) == 0), pick(3), pick(9),
                              pick(3)});
            if (passes.back().write) {
                last_slope = slope;
            }
            passes.back().from = pick(3);
            passes.back().to = (passes.back().from + 1 + pick(2)) % 3;
        }
        if (seed % 4 == 0) {
            // All of the depth is drawn at the guest's size, a clear of it is left out, and a half
            // is shaded.
            const u32 slope = 1 + pick(SLOPES - 1);
            passes.back().clear = 0;
            passes.back().condition = 0;
            passes.push_back(
                {false, passes.back().over, false, true, slope, LESS, true, 0, 0, LEFT_OUT});
            passes.push_back(
                {false, passes.back().over, true, false, slope, EQUAL, false, 1 + pick(2), 3, 0});
        }
        if (seed % 4 == 1) {
            // One is drawn and copied to another, and that to the third, which is shaded once the
            // one in between has something else or was cleared.
            if (pick(2) == 0) {
                passes.clear(); // Those before can mark the first one, which hides a missing mark.
            }
            const u32 first = pick(3);
            const u32 second = (first + 1 + pick(2)) % 3;
            const u32 third = 3 - first - second;
            const u32 slope = 1 + pick(SLOPES - 1);
            const u32 part = pick(2) * (1 + pick(2));
            passes.push_back({false, first, false, false, 0, LESS, true, 0, 0, 0});
            passes.push_back({false, first, false, false, slope, LESS, true, 0, 3, 0});
            passes.push_back({true, 0, false, false, 0, 0, false, part, 3, 0, first, second});
            passes.push_back({true, 0, false, false, 0, 0, false, part, 3, 0, second, third});
            if (pick(2) != 0) {
                passes.push_back(
                    {false, second, false, false, SLOPES - 1, LESS, true, 0, pick(2) * 3, 0});
            }
            passes.push_back({false, third, true, pick(3) != 0, slope, EQUAL, false, part, 3, 0});
        }
        // What each quarter has: the slope in front, and the colour
        std::array<std::array<s32, 4>, 3> fronts;
        fronts.fill({-1, -1, -1, -1});
        std::array<s32, 4> shown{-1, -1, -1, -1};
        const auto covers = [](u32 part, u32 quarter) {
            return part == 0 || (part == 1 ? quarter % 2 == 0 : quarter < 2);
        };
        std::string trace;
        std::erase_if(passes, [&](const Pass& pass) {
            if (pass.copy) {
                for (u32 quarter = 0; quarter < 4; ++quarter) {
                    if (covers(pass.part, quarter)) {
                        fronts[pass.to][quarter] = fronts[pass.from][quarter];
                    }
                }
                return false;
            }
            std::array<s32, 4>& front = fronts[pass.over];
            const s32 slope = static_cast<s32>(pass.slope);
            for (u32 quarter = 0; quarter < 4; ++quarter) {
                // Rounding decides whether something is in front of itself.
                if (covers(pass.part, quarter) && pass.func != EQUAL && slope == front[quarter]) {
                    return true;
                }
            }
            for (u32 quarter = 0; quarter < 4; ++quarter) {
                const s32 there = front[quarter];
                const bool passed = pass.func == EQUAL ? slope == there : slope > there;
                if (!covers(pass.part, quarter) || !passed) {
                    continue;
                }
                equal_draws += slope == there;
                if (pass.colors) {
                    shown[quarter] = slope;
                }
                if (pass.write) {
                    front[quarter] = slope;
                }
            }
            for (u32 quarter = 0; quarter < 4 && pass.clear < 3; ++quarter) {
                if (covers(pass.clear, quarter) && pass.condition != LEFT_OUT) {
                    front[quarter] = -1;
                }
            }
            return false;
        });
        for (const Pass& pass : passes) {
            if (pass.copy) {
                trace += fmt::format("copy {} to {} part {}; ", pass.from, pass.to, pass.part);
                continue;
            }
            trace += fmt::format("over {}: {}{} slope {} func {}{} part {}; ", pass.over,
                                 pass.colors ? "colour" : "depth", pass.unscaled ? " unscaled" : "",
                                 pass.slope, pass.func, pass.write ? " write" : "", pass.part);
            if (pass.clear < 3) {
                trace += fmt::format("clear part {} condition {}; ", pass.clear, pass.condition);
            }
        }
        // The first frame can't know which targets come after the depth.
        for (u32 frame = 0; frame < 3; ++frame) {
            std::vector<u64> list;
            const auto rect = [&](s32 width, s32 height) {
                Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
                     Bytes(VC::ScissorRect{0, 0, width, height}));
            };
            if (seq == 0) {
                rect(64, 64);
                for (u32 i = 0; i < SLOPES; ++i) {
                    SetTargets(list, {Target(SOURCES + i)});
                    ClearColor(list, {static_cast<float>(i + 1) * 0.2f, 0, 0, 1});
                }
            }
            rect(WIDTH, HEIGHT);
            SetTargets(list, {Target(COLOR)});
            ClearColor(list, {0, 0, 0, 1});
            Push(list, VC::Op::SetViewports, VC::SetViewportsPayload{0, 1},
                 Bytes(VC::ViewportRect{0, 0, static_cast<f32>(WIDTH), static_cast<f32>(HEIGHT)}));
            Push(list, VC::Op::BindProgram, VC::BindProgramPayload{VERTEX, 1});
            const auto copy_depth = [&](u32 from, u32 to, u32 part) {
                VC::CopyTextureToTexturePayload copy{};
                copy.src = {.serial = DEPTHS[from], .level = 0, .layer = 0};
                copy.dst = {.serial = DEPTHS[to], .level = 0, .layer = 0};
                copy.src_region = copy.dst_region = {
                    0, 0, 0, part == 1 ? WIDTH / 2 : WIDTH, part == 2 ? HEIGHT / 2 : HEIGHT, 1};
                Push(list, VC::Op::CopyTextureToTexture, copy);
            };
            SetTargets(list, {}, Target(DEPTH));
            if (seed % 3 == 0) {
                rect(WIDTH / 2, HEIGHT);
                Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{1.0f, 1, 0, 0});
                Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
                     Bytes(VC::ScissorRect{WIDTH / 2, 0, WIDTH / 2, HEIGHT}));
            }
            Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{1.0f, 1, 0, 0});
            copy_depth(0, 1, 0);
            copy_depth(0, 2, 0);
            for (const Pass& pass : passes) {
                if (pass.copy) {
                    copy_depth(pass.from, pass.to, pass.part);
                    continue;
                }
                std::vector<VC::RenderTargetRef> colors;
                if (pass.colors) {
                    colors.push_back(Target(COLOR));
                }
                if (pass.unscaled) {
                    colors.push_back(Target(LEVELS));
                }
                SetTargets(list, colors, Target(DEPTHS[pass.over]));
                rect(pass.part == 1 ? WIDTH / 2 : WIDTH, pass.part == 2 ? HEIGHT / 2 : HEIGHT);
                using DepthStencil = VideoCommon::Nvn::DepthStencilState;
                u64 state = DepthStencil::WithDepthTestEnable(DepthStencil::Defaults(), true);
                state = DepthStencil::WithDepthFunc(state, pass.func);
                state = DepthStencil::WithDepthWriteEnable(state, pass.write);
                Push(list, VC::Op::BindState,
                     VC::BindStatePayload{static_cast<u32>(VC::StateKind::DepthStencil), 8},
                     Bytes(state));
                Push(list, VC::Op::BindProgram,
                     VC::BindProgramPayload{pass.colors ? FRAGMENT : 0, 2});
                Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
                     Bytes(u64{pass.slope + 1} | 1ULL << 20));
                Push(list, VC::Op::BindStorageBuffers,
                     VC::BindBuffersPayload{.stage = 0, .count = 1},
                     Bytes(VC::BufferRange{BUFFER_POOL_VA + CORNERS + pass.slope * 256, 256}));
                Push(list, VC::Op::Draw,
                     VC::DrawPayload{.mode = 4, .count = 3, .instance_count = 1});
                if (pass.clear >= 3) {
                    continue;
                }
                rect(pass.clear == 1 ? WIDTH / 2 : WIDTH, pass.clear == 2 ? HEIGHT / 2 : HEIGHT);
                if (pass.condition != 0) {
                    Push(list, VC::Op::SetRenderCondition,
                         VC::SetRenderConditionPayload{
                             0, 0, BUFFER_POOL_VA + CONDITIONS + (pass.condition - 1) * 24});
                }
                Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{1.0f, 1, 0, 0});
                Push(list, VC::Op::SetRenderCondition, VC::SetRenderConditionPayload{1, 0, 0});
            }
            VC::CopyBufferTexturePayload copy{};
            copy.buffer = BUFFER_POOL_VA;
            copy.texture = {.serial = COLOR, .level = 0, .layer = 0};
            copy.region = {0, 0, 0, WIDTH, HEIGHT, 1};
            Push(list, VC::Op::CopyTextureToBuffer, copy);
            PushEnd(list);
            auto submission = MakeSubmission(++seq, std::move(list), kept);
            submission.texture_pool_snapshot =
                VC::IdSnapshot{std::make_shared<const std::vector<u64>>(ids)};
            submission.sampler_pool_snapshot = VC::IdSnapshot{
                std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SAMPLER})};
            context.Submit(std::move(submission));
            context.Present({.seq = ++seq});
            REQUIRE(context.Wait(seq, 20s));
        }
        // The marks of this scene run out, or they'd hide what the next one misses.
        for (u32 frame = 0; frame < 6; ++frame) {
            context.Present({.seq = ++seq});
        }
        u32 wrong = 0;
        for (s32 y = 0; y < HEIGHT; ++y) {
            for (s32 x = 0; x < WIDTH; ++x) {
                // Copies between the sizes blur the edges of the halves.
                if (std::abs(x - WIDTH / 2) < 4 || std::abs(y - HEIGHT / 2) < 4) {
                    continue;
                }
                const s32 expected = 51 * (shown[(y >= HEIGHT / 2) * 2 + (x >= WIDTH / 2)] + 1);
                wrong += std::abs(buffer[(y * WIDTH + x) * 4] - expected) > 1;
            }
        }
        CAPTURE(seed, trace);
        CHECK(wrong == 0);
    }
    CHECK(equal_draws > 30);
    std::vector<VC::SinkStat> rows;
    context.CollectStats(rows);
    const auto row = std::ranges::find_if(rows, [](const VC::SinkStat& stat) {
        return stat.reason.find("passes drawn at the scaled size") != std::string::npos;
    });
    REQUIRE(row != rows.end());
    CAPTURE(row->count, equal_draws);
    CHECK(row->count > 400);
    CHECK(context.Stats().ops_failed == 0);
    CHECK(context.Stats().ops_unsupported == 0);
}
