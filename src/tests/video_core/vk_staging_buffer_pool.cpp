// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_staging_buffer_entries.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_stream_ring.h"

TEST_CASE("StreamRing: ExtendTick protects regions across mid-configure flushes", "[video_core]") {
    constexpr size_t RegionSize = 4096;
    constexpr size_t NumRegions = 4;
    Vulkan::StreamRing<NumRegions> ring(RegionSize * NumRegions, 256);

    u64 gpu_done = 0;
    const auto is_free = [&](u64 tick) { return gpu_done >= tick; };

    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == 0U);
    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == RegionSize);
    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == RegionSize * 2);
    REQUIRE(ring.Allocate(RegionSize - 256, 1, is_free) == RegionSize * 3);

    ring.ExtendTick(1, 2);

    gpu_done = 1;
    REQUIRE_FALSE(ring.Allocate(256, 3, is_free).has_value());

    gpu_done = 2;
    const auto wrapped = ring.Allocate(RegionSize - 256, 3, is_free);
    REQUIRE(wrapped == 0U);
}

TEST_CASE("StreamRing: epochs track region reuse and touch extends lifetime", "[video_core]") {
    constexpr size_t RegionSize = 4096;
    constexpr size_t NumRegions = 4;
    Vulkan::StreamRing<NumRegions> ring(RegionSize * NumRegions, 256);

    u64 gpu_done = 0;
    const auto is_free = [&](u64 tick) { return gpu_done >= tick; };
    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == 0U);
    const auto [epoch0, epoch1] = ring.RegionEpochs(0, RegionSize);
    REQUIRE(epoch0 != 0);
    REQUIRE(epoch1 == epoch0);
    REQUIRE(ring.IsRangeReusable(0, RegionSize, epoch0, epoch1));
    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == RegionSize);
    REQUIRE(ring.Allocate(RegionSize, 1, is_free) == RegionSize * 2);

    ring.TouchRange(0, RegionSize, 5);
    gpu_done = 4;
    REQUIRE_FALSE(ring.Allocate(RegionSize, 6, is_free).has_value());

    gpu_done = 5;
    REQUIRE(ring.Allocate(RegionSize, 6, is_free) == 0U);
    REQUIRE_FALSE(ring.IsRangeReusable(0, RegionSize, epoch0, epoch1));
    const auto [epoch2, epoch3] = ring.RegionEpochs(0, RegionSize);
    REQUIRE(ring.IsRangeReusable(0, RegionSize, epoch2, epoch3));
}

TEST_CASE("Vulkan staging: failures are logged once in ten seconds for each size",
          "[vulkan_staging_oom]") {
    Vulkan::StagingFailureLog log;
    const Vulkan::StagingFailureLog::Clock::time_point start{std::chrono::hours{1}};
    CHECK(log.ShouldLog(24 << 20, start));
    CHECK_FALSE(log.ShouldLog(24 << 20, start + std::chrono::seconds{9}));
    CHECK(log.ShouldLog(48 << 20, start + std::chrono::seconds{9}));
    CHECK(log.ShouldLog(24 << 20, start + std::chrono::seconds{10}));
    CHECK(log.ShouldLog(0, start));
    CHECK(log.ShouldLog(~size_t{0}, start));
}

namespace {

struct StagingEntry {
    u64 tick{};
    u32 id{};
};

}

TEST_CASE("Staging retirement preserves the reusable entry and its tick",
          "[video_core][staging_buffer]") {
    Vulkan::StagingBufferEntries<StagingEntry> cache;
    cache.deferred.emplace(7, StagingEntry{.tick = 1, .id = 9});

    CHECK(cache.RetireDeferred(7, 5));
    CHECK(cache.deferred.empty());
    REQUIRE(cache.entries.size() == 1);
    CHECK(cache.entries.front().tick == 5);
    CHECK(cache.entries.front().id == 9);
    CHECK_FALSE(cache.RetireDeferred(7, 6));
}
