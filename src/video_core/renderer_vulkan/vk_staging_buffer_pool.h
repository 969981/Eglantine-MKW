// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "common/bit_util.h"
#include "common/common_types.h"
#include "video_core/buffer_cache/command_arena.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_entries.h"
#include "video_core/renderer_vulkan/vk_stream_ring.h"

#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

struct StagingBufferRef {
    VkBuffer buffer;
    VkDeviceAddress device_address;
    VkDeviceSize offset;
    std::span<u8> mapped_span;
    MemoryUsage usage;
    u32 log2_level;
    u64 index;
    u64 stream_epoch0{};
    u64 stream_epoch1{};
};

class StagingFailureLog {
public:
    using Clock = std::chrono::steady_clock;

    [[nodiscard]] bool ShouldLog(size_t size, Clock::time_point now) noexcept {
        auto& last = logged[Common::Log2Ceil((std::max)(size, size_t{1}))];
        if (last && now - *last < std::chrono::seconds{10}) {
            return false;
        }
        last = now;
        return true;
    }

private:
    std::array<std::optional<Clock::time_point>, sizeof(size_t) * CHAR_BIT + 1> logged{};
};

class StagingBufferPool {
public:
    static constexpr size_t NUM_SYNCS = 16;

    explicit StagingBufferPool(const Device& device, MemoryAllocator& memory_allocator,
                               Scheduler& scheduler,
                               const VideoCommon::ArenaClock* clock = nullptr,
                               u32 stream_divisor = 1, bool unshared = false);
    ~StagingBufferPool();

    [[nodiscard]] std::optional<StagingBufferRef> TryRequest(size_t size, MemoryUsage usage,
                                                             bool deferred = false);

    StagingBufferRef Request(size_t size, MemoryUsage usage, bool deferred = false);

    void FreeDeferred(StagingBufferRef& ref) noexcept;

    [[nodiscard]] VkBuffer StreamBuf() const noexcept {
        return stream_buffer ? *stream_buffer : VK_NULL_HANDLE;
    }

    [[nodiscard]] bool IsStreamRangeReusable(VkDeviceSize offset, size_t size, u64 epoch0,
                                             u64 epoch1) const noexcept {
        const auto lock = LockSharedPool();
        return stream_ring.IsRangeReusable(static_cast<size_t>(offset), size, epoch0, epoch1);
    }

    void TouchStreamRange(VkDeviceSize offset, size_t size) noexcept {
        const auto lock = LockSharedPool();
        stream_ring.TouchRange(static_cast<size_t>(offset), size, Now());
    }

    void ExtendTick(u64 from_tick) noexcept;

    void TickFrame();

    void ReleaseMemory();

    [[nodiscard]] u64 CachedBytes(MemoryUsage usage);

private:
    struct StagingBuffer {
        vk::Buffer buffer;
        VkDeviceAddress device_address;
        std::span<u8> mapped_span;
        MemoryUsage usage;
        u32 log2_level;
        u64 index;
        u64 tick = 0;

        StagingBufferRef Ref() const noexcept {
            return {
                .buffer = *buffer,
                .device_address = device_address,
                .offset = 0,
                .mapped_span = mapped_span,
                .usage = usage,
                .log2_level = log2_level,
                .index = index,
            };
        }
    };

    static constexpr size_t NUM_LEVELS = sizeof(size_t) * CHAR_BIT;
    using StagingBuffers = StagingBufferEntries<StagingBuffer>;
    using StagingBuffersCache = std::array<StagingBuffers, NUM_LEVELS>;

    void EnsureStreamBuffer();

    std::optional<StagingBufferRef> GetStreamBuffer(size_t size);

    template <typename F>
    auto WithRegionFree(F&& f) const;

    std::optional<StagingBufferRef> GetStagingBuffer(size_t size, MemoryUsage usage,
                                                     bool deferred);

    std::optional<StagingBufferRef> TryGetReservedBuffer(size_t size, MemoryUsage usage,
                                                         bool deferred);

    std::optional<StagingBufferRef> CreateStagingBuffer(size_t size, MemoryUsage usage,
                                                        bool deferred);

    StagingBuffersCache& GetCache(MemoryUsage usage);

    void ReleaseCache(MemoryUsage usage);

    [[nodiscard]] std::unique_lock<std::mutex> LockSharedPool() const;
    void ReleaseMemoryLocked();

    void ReleaseIdleBuffers();

    void ReleaseLevel(StagingBuffersCache& cache, size_t log2);
    [[nodiscard]] u64 Now() const noexcept;
    [[nodiscard]] bool IsFree(u64 tick) const noexcept;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    const VideoCommon::ArenaClock* clock;
    const bool shared_pool;
    mutable std::mutex pool_mutex;

    vk::Buffer stream_buffer;
    VkDeviceAddress stream_buffer_address{};
    std::span<u8> stream_pointer;
    VkDeviceSize stream_buffer_size;

    StreamRing<NUM_SYNCS> stream_ring;

    std::mutex cache_mutex;
    StagingBuffersCache device_local_cache;
    StagingBuffersCache upload_cache;
    StagingBuffersCache download_cache;

    size_t current_delete_level = 0;
    u64 buffer_index = 0;
    u64 unique_ids{};
};

}
