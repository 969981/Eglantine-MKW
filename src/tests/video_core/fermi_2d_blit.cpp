// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <exception>
#include <functional>
#include <span>
#include <tuple>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace {

class CountingRasterizer final : public VideoCore::RasterizerInterface {
public:
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&, bool) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}
    bool AccelerateSurfaceCopy(const Tegra::Engines::Fermi2D::Surface&,
                               const Tegra::Engines::Fermi2D::Surface&,
                               const Tegra::Engines::Fermi2D::Config&) override {
        ++surface_copies;
        return true;
    }

    u32 surface_copies{};
};

struct BlitFixture {
    BlitFixture() {
        memory.BindRasterizer(&rasterizer);
        engine.BindRasterizer(&rasterizer);
    }

    void Write(u32 method, u32 value) {
        engine.CallMethod(system, method, value, false);
    }

    void Configure(Tegra::Engines::Fermi2D::MemoryLayout src_layout, u32 src_width,
                   u32 src_height, u32 src_pitch, Tegra::Engines::Fermi2D::MemoryLayout dst_layout,
                   u32 dst_width, u32 dst_height, u32 dst_pitch) {
        using Surface = Tegra::Engines::Fermi2D::Surface;
        constexpr u32 format = static_cast<u32>(Tegra::RenderTargetFormat::A8R8G8B8_UNORM);
        Write(FERMI2D_REG_INDEX(src.format), format);
        Write(FERMI2D_REG_INDEX(src.linear), static_cast<u32>(src_layout));
        Write(FERMI2D_REG_INDEX(src.width), src_width);
        Write(FERMI2D_REG_INDEX(src.height), src_height);
        Write(FERMI2D_REG_INDEX(src.pitch), src_pitch);
        Write(FERMI2D_REG_INDEX(dst.format), format);
        Write(FERMI2D_REG_INDEX(dst.linear), static_cast<u32>(dst_layout));
        Write(FERMI2D_REG_INDEX(dst.width), dst_width);
        Write(FERMI2D_REG_INDEX(dst.height), dst_height);
        Write(FERMI2D_REG_INDEX(dst.pitch), dst_pitch);
        Write(FERMI2D_REG_INDEX(operation),
              static_cast<u32>(Tegra::Engines::Fermi2D::Operation::SrcCopy));
        Write(FERMI2D_REG_INDEX(pixels_from_memory.dst_width), 4);
        Write(FERMI2D_REG_INDEX(pixels_from_memory.dst_height), 4);
        static_assert(sizeof(Surface) == 0x28);
    }

    void Trigger() {
        engine.CallMethod(system, FERMI2D_REG_INDEX(pixels_from_memory.src_y0) + 1, 0, true);
    }

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31, 16};
    CountingRasterizer rasterizer;
    Tegra::Engines::Fermi2D engine{memory};
};

}

TEST_CASE("Fermi2D skips blits with empty or sub-pixel surfaces",
          "[video_core][fermi2d]") {
    using MemoryLayout = Tegra::Engines::Fermi2D::MemoryLayout;
    const auto block_linear = MemoryLayout::BlockLinear;
    const auto pitch = MemoryLayout::Pitch;

    {
        BlitFixture f;
        f.Configure(block_linear, 4, 4, 0, block_linear, 4, 4, 0);
        f.Trigger();
        CHECK(f.rasterizer.surface_copies == 1);
    }
    for (const auto [src_layout, src_width, src_height, src_pitch, dst_layout, dst_width,
                     dst_height, dst_pitch] : {
             std::tuple{block_linear, 4, 0, 0, block_linear, 4, 4, 0},
             std::tuple{block_linear, 4, 4, 0, block_linear, 4, 0, 0},
             std::tuple{block_linear, 0, 4, 4, block_linear, 4, 4, 0},
             std::tuple{block_linear, 4, 4, 0, block_linear, 0, 4, 4},
             std::tuple{pitch, 4, 4, 2, block_linear, 4, 4, 0},
             std::tuple{block_linear, 4, 4, 0, pitch, 4, 4, 2},
         }) {
        CAPTURE(src_layout, src_width, src_height, src_pitch, dst_layout, dst_width, dst_height,
                dst_pitch);
        BlitFixture f;
        f.Configure(src_layout, src_width, src_height, src_pitch, dst_layout, dst_width,
                    dst_height, dst_pitch);
        f.Trigger();
        CHECK(f.rasterizer.surface_copies == 0);
    }
    for (const auto [src_width, src_pitch, dst_width, dst_pitch] :
         {std::tuple{0U, 4U, 4U, 4U}, std::tuple{4U, 4U, 0U, 4U}, std::tuple{0U, 16U, 0U, 16U}}) {
        CAPTURE(src_width, src_pitch, dst_width, dst_pitch);
        BlitFixture f;
        f.Configure(pitch, src_width, 4, src_pitch, pitch, dst_width, 4, dst_pitch);
        f.Trigger();
        CHECK(f.rasterizer.surface_copies == 1);
    }
}
