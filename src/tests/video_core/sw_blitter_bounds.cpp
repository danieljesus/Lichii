// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <optional>
#include <limits>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/sw_blitter/blitter.h"
#include "video_core/engines/sw_blitter/converter.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {

struct BlitFixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};

    static constexpr GPUVAddr SrcBase = 0x100000;
    static constexpr GPUVAddr DstBase = 0x140000;
    static constexpr u64 MapSize = 0x80000;
    static constexpr u32 Side = 64;
    static constexpr u32 Pitch = Side * 4;

    BlitFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        u8* bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, MapSize);
        for (u64 page = 0; page < MapSize / 0x1000; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, MapSize, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(SrcBase, 0x10000, MapSize, Tegra::PTEKind::PITCH, true);
    }
    ~BlitFixture() {
        memory.reset();
        device.Unmap(0x10000, MapSize);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    static Tegra::Engines::Fermi2D::Surface MakeSurface(GPUVAddr address) {
        Tegra::Engines::Fermi2D::Surface surface{};
        surface.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        surface.linear = Tegra::Engines::Fermi2D::MemoryLayout::Pitch;
        surface.depth = 1;
        surface.pitch = Pitch;
        surface.width = Side;
        surface.height = Side;
        surface.addr_upper = static_cast<u32>(address >> 32);
        surface.addr_lower = static_cast<u32>(address);
        return surface;
    }

    static Tegra::Engines::Fermi2D::Config MakeConfig() {
        Tegra::Engines::Fermi2D::Config config{};
        config.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        config.filter = Tegra::Engines::Fermi2D::Filter::Point;
        config.src_x0 = 0;
        config.src_y0 = 0;
        config.src_x1 = Side;
        config.src_y1 = Side;
        config.dst_x0 = 0;
        config.dst_y0 = 0;
        config.dst_x1 = Side;
        config.dst_y1 = Side;
        return config;
    }

    std::vector<u8> ReadGpu(GPUVAddr addr, std::size_t size) {
        std::vector<u8> out(size);
        memory->ReadBlock(addr, out.data(), size);
        return out;
    }
};

} // namespace

TEST_CASE("SoftwareBlit refuses a blit whose wrapped extent exceeds the surface",
          "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    auto config = BlitFixture::MakeConfig();

    std::vector<u8> sentinel(0x100, 0xCD);
    f.memory->WriteBlock(BlitFixture::DstBase, sentinel.data(), sentinel.size());

    // x1 < x0 wraps the u32 extent to ~4 billion pixels.
    config.src_x0 = 16;
    config.src_x1 = 8;
    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    CHECK(!blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
}

TEST_CASE("SoftwareBlit treats a zero extent as a no-op", "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    auto config = BlitFixture::MakeConfig();

    std::vector<u8> sentinel(0x100, 0xCD);
    f.memory->WriteBlock(BlitFixture::DstBase, sentinel.data(), sentinel.size());

    config.dst_x1 = config.dst_x0;
    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    CHECK(blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
}

TEST_CASE("SoftwareBlit still copies an in-range pitch blit", "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    auto config = BlitFixture::MakeConfig();

    std::vector<u8> pattern(BlitFixture::Pitch * BlitFixture::Side);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<u8>(i * 7 + 3);
    }
    f.memory->WriteBlock(BlitFixture::SrcBase, pattern.data(), pattern.size());

    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    CHECK(blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, pattern.size()) == pattern);
}

TEST_CASE("SoftwareBlit copies between pitch surfaces whose width register is 0",
          "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    src.width = 0;
    dst.width = 0;
    auto config = BlitFixture::MakeConfig();

    const std::vector<u8> pattern(BlitFixture::Pitch * BlitFixture::Side, 0xAB);
    f.memory->WriteBlock(BlitFixture::SrcBase, pattern.data(), pattern.size());

    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    CHECK(blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, pattern.size()) == pattern);
}

TEST_CASE("SoftwareBlit snapshots packed surfaces before writing overlapping pages",
          "[video_core][sw_blitter]") {
    using Layout = Tegra::Engines::Fermi2D::MemoryLayout;
    BlitFixture f;
    constexpr u32 width = 256;
    constexpr u32 height = 128;
    constexpr size_t bytes = width * height * 4;
    constexpr size_t chunk = 0x10000;
    constexpr auto base = BlitFixture::SrcBase;
    f.memory->Unmap(base, BlitFixture::MapSize);
    for (u64 page = 0; page < BlitFixture::MapSize / chunk; ++page) {
        f.memory->Map(base + page * chunk, 0x10000 + (page ^ 1) * chunk, chunk,
                      Tegra::PTEKind::PITCH, false);
    }
    REQUIRE_FALSE(f.memory->GetSpan(base, bytes));
    std::vector<u8> initial(BlitFixture::MapSize);
    for (size_t i = 0; i < initial.size(); ++i) {
        initial[i] = static_cast<u8>((i * 13) ^ (i >> 8) ^ (i >> 16));
    }
    f.memory->EnableNativeTiling();
    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    for (auto layout : {Layout::Pitch, Layout::BlockLinear}) {
        for (size_t from : {size_t{0}, chunk}) {
            const size_t to = chunk - from;
            auto src = BlitFixture::MakeSurface(base + from);
            src.linear = layout;
            src.width = width;
            src.height = height;
            src.pitch = width * 4;
            src.block_height.Assign(2);
            auto dst = src;
            dst.addr_lower = static_cast<u32>(base + to);
            auto cfg = BlitFixture::MakeConfig();
            cfg.src_x1 = cfg.dst_x1 = width;
            cfg.src_y1 = cfg.dst_y1 = height;
            f.memory->WriteBlock(base, initial.data(), initial.size());
            auto expected = initial;
            std::memcpy(expected.data() + to, initial.data() + from, bytes);
            std::pair<GPUVAddr, size_t> written{};
            REQUIRE(blit.Blit(src, dst, cfg, &written));
            CHECK(f.ReadGpu(base, initial.size()) == expected);
            if (layout == Layout::BlockLinear) {
                CHECK(written == std::pair<GPUVAddr, size_t>{base + to, bytes});
            } else {
                CHECK(written.second == 0);
            }
            auto next = dst;
            next.addr_lower = BlitFixture::DstBase;
            REQUIRE(blit.Blit(dst, next, cfg));
            std::memcpy(expected.data() + (BlitFixture::DstBase - base), initial.data() + from,
                        bytes);
            CHECK(f.ReadGpu(base, initial.size()) == expected);
        }
    }
}

TEST_CASE("SoftwareBlit preserves padding in a complete surface copy", "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    auto cfg = BlitFixture::MakeConfig();
    src.height = dst.height = cfg.src_y1 = cfg.dst_y1 = 8;
    const bool tiled = GENERATE(false, true);
    if (tiled) {
        src.linear = dst.linear = Tegra::Engines::Fermi2D::MemoryLayout::BlockLinear;
        src.block_height.Assign(1);
        dst.block_height.Assign(1);
    } else {
        src.pitch = dst.pitch = BlitFixture::Pitch + 32;
    }
    const std::vector<u8> source(4096, 0xAC);
    std::vector<u8> expected(4096, 0x37);
    f.memory->WriteBlock(src.Address(), source.data(), source.size());
    f.memory->WriteBlock(dst.Address(), expected.data(), expected.size());
    const size_t stride = tiled ? 1024 : src.pitch;
    const size_t copied = tiled ? 512 : BlitFixture::Pitch;
    for (size_t i = 0; i < BlitFixture::Pitch * src.height / copied; ++i) {
        std::memset(expected.data() + i * stride, 0xAC, copied);
    }
    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    REQUIRE(blit.Blit(src, dst, cfg));
    CHECK(f.ReadGpu(dst.Address(), expected.size()) == expected);
}

TEST_CASE("SoftwareBlit still copies the lines a block linear surface has of a taller blit",
          "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    src.linear = Tegra::Engines::Fermi2D::MemoryLayout::BlockLinear;
    dst.linear = Tegra::Engines::Fermi2D::MemoryLayout::BlockLinear;
    auto config = BlitFixture::MakeConfig();
    config.src_y1 = BlitFixture::Side + 8;
    config.dst_y1 = BlitFixture::Side + 8;

    const std::vector<u8> pattern(BlitFixture::Pitch * BlitFixture::Side, 0xAB);
    f.memory->WriteBlock(BlitFixture::SrcBase, pattern.data(), pattern.size());

    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
    CHECK(blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, pattern.size()) == pattern);
}

TEST_CASE("SoftwareBlit refuses a copy of 4 GiB", "[video_core][sw_blitter]") {
    BlitFixture f;
    auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase);
    auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase);
    const std::vector<u8> sentinel(0x100, 0xCD);
    f.memory->WriteBlock(BlitFixture::DstBase, sentinel.data(), sentinel.size());
    Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

    // 65536 x 16384 pixels of 4 bytes, on either side.
    auto config = BlitFixture::MakeConfig();
    config.src_x1 = 0x10000;
    config.src_y1 = 0x4000;
    CHECK(!blit.Blit(src, dst, config));
    config = BlitFixture::MakeConfig();
    config.dst_x1 = 0x10000;
    config.dst_y1 = 0x4000;
    CHECK(!blit.Blit(src, dst, config));
    // A span that a signed difference can't hold.
    config = BlitFixture::MakeConfig();
    config.src_x0 = std::numeric_limits<s32>::min();
    config.src_x1 = std::numeric_limits<s32>::max();
    CHECK(!blit.Blit(src, dst, config));
    CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
}

TEST_CASE("SoftwareBlit converts packed colours through RGBA", "[video_core][sw_blitter][typed_blit]") {
    using Format = Tegra::RenderTargetFormat;
    Tegra::Engines::Blitter::ConverterFactory factory;
    const auto rgba = factory.GetFormatConverter(Format::A8B8G8R8_UNORM);
    const auto bgra = factory.GetFormatConverter(Format::A8R8G8B8_UNORM);
    const auto rgb565 = factory.GetFormatConverter(Format::R5G6B5_UNORM);
    const auto half = factory.GetFormatConverter(Format::R16G16B16A16_FLOAT);
    std::array<f32, 4> pixel{};
    std::array<u8, 4> bytes{};
    std::array<u8, 2> packed{};
    std::array<u8, 8> wide{};
    rgba->ConvertTo(std::array<u8, 4>{255, 0, 0, 255}, pixel);
    bgra->ConvertFrom(pixel, bytes);
    CHECK(bytes == std::array<u8, 4>{0, 0, 255, 255});
    rgb565->ConvertFrom(pixel, packed);
    CHECK(std::bit_cast<u16>(packed) == 0xf800);
    half->ConvertFrom(pixel, wide);
    CHECK(std::bit_cast<std::array<u16, 4>>(wide) == std::array<u16, 4>{0x3c00, 0, 0, 0x3c00});

    half->ConvertTo(std::bit_cast<decltype(wide)>(std::array<u16, 4>{0x3c00, 0x3800, 0x3400, 0}),
                    pixel);
    rgba->ConvertFrom(pixel, bytes);
    CHECK(bytes == std::array<u8, 4>{255, 128, 64, 0});
    half->ConvertFrom(std::array<f32, 4>{-0.0f, 0x1p-24f, 1.0f + 0x1p-11f, 1.0f + 3 * 0x1p-11f},
                      wide);
    CHECK(std::bit_cast<std::array<u16, 4>>(wide) ==
          std::array<u16, 4>{0x8000, 1, 0x3c00, 0x3c02});
    half->ConvertTo(wide, pixel);
    CHECK(pixel == std::array<f32, 4>{-0.0f, 0x1p-24f, 1.0f, 1.0f + 0x1p-9f});
    rgba->ConvertFrom(std::array<f32, 4>{-1, 2, 0.5f, std::numeric_limits<f32>::quiet_NaN()}, bytes);
    CHECK(bytes == std::array<u8, 4>{0, 255, 128, 0});
}

TEST_CASE("SoftwareBlit preserves colour across A8 and X8 layouts", "[video_core][sw_blitter]") {
    using Format = Tegra::RenderTargetFormat;
    Tegra::Engines::Blitter::ConverterFactory factory;
    const auto rgba = factory.GetFormatConverter(Format::A8B8G8R8_UNORM);
    std::array<f32, 4> pixel{};
    std::array<u8, 4> bytes{};
    for (const auto format : {Format::X8B8G8R8_UNORM, Format::X8B8G8R8_SRGB,
                              Format::X8R8G8B8_UNORM, Format::X8R8G8B8_SRGB}) {
        const auto rgbx = factory.GetFormatConverter(format);
        rgba->ConvertTo(std::array<u8, 4>{255, 255, 0, 0}, pixel);
        rgbx->ConvertFrom(pixel, bytes);
        if (format == Format::X8B8G8R8_UNORM || format == Format::X8B8G8R8_SRGB) {
            CHECK(bytes == std::array<u8, 4>{255, 255, 0, 255});
        } else {
            CHECK(bytes == std::array<u8, 4>{0, 255, 255, 255});
        }
        bytes[3] = 0;
        rgbx->ConvertTo(bytes, pixel);
        rgba->ConvertFrom(pixel, bytes);
        CHECK(bytes == std::array<u8, 4>{255, 255, 0, 255});
    }
}
