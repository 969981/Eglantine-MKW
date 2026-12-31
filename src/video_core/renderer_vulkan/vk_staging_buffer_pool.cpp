// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/bit_util.h"
#include "common/common_types.h"
#include "common/literals.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
namespace {

using namespace Common::Literals;

constexpr VkDeviceSize MAX_ALIGNMENT = 256;

#if defined(__FreeBSD__)
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 128_MiB;
#else
constexpr VkDeviceSize MAX_STREAM_BUFFER_SIZE = 128_MiB;
#endif

constexpr VkDeviceSize STREAM_BUFFER_TAIL = 64_KiB;

size_t GetStreamBufferSize(const Device& device) {
    if (!device.HasDebuggingToolAttached()) {
        if (device.IsIntegrated()) {
            VkDeviceSize heap_size = 0;
            ForEachDeviceLocalHostVisibleHeap(
                device, [&heap_size](size_t, VkMemoryHeap& heap) {
                    heap_size = (std::max)(heap_size, heap.size);
                });
            if (heap_size != 0 && heap_size <= MAX_STREAM_BUFFER_SIZE) {
                return Common::AlignUp(heap_size * 3 / 4, MAX_ALIGNMENT);
            }
        }
        return MAX_STREAM_BUFFER_SIZE;
    }

    VkDeviceSize size{0};
    bool has_device_local_host_visible_heap{};
    ForEachDeviceLocalHostVisibleHeap(device, [&size, &has_device_local_host_visible_heap](
                                                  size_t index, VkMemoryHeap& heap) {
        has_device_local_host_visible_heap = true;
        size = (std::max)(size, heap.size);
    });
    if (has_device_local_host_visible_heap) {
        if (size <= MAX_STREAM_BUFFER_SIZE) {
            size = size * 40 / 100;
        }
    } else {
        size = MAX_STREAM_BUFFER_SIZE;
    }
    return (std::min)(Common::AlignUp(size, MAX_ALIGNMENT), MAX_STREAM_BUFFER_SIZE);
}
}

StagingBufferPool::StagingBufferPool(const Device& device_, MemoryAllocator& memory_allocator_,
                                     Scheduler& scheduler_,
                                     const VideoCommon::ArenaClock* clock_, u32 stream_divisor,
                                     bool unshared)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_}, clock{clock_},
      shared_pool{!unshared && clock == nullptr && scheduler.BufferArenaEnabled()},
      stream_buffer_size{Common::AlignDown(GetStreamBufferSize(device) / stream_divisor,
                                           MAX_ALIGNMENT)},
      stream_ring{stream_buffer_size, MAX_ALIGNMENT} {}

StagingBufferPool::~StagingBufferPool() = default;

std::unique_lock<std::mutex> StagingBufferPool::LockSharedPool() const {
    std::unique_lock lock{pool_mutex, std::defer_lock};
    if (shared_pool) {
        lock.lock();
    }
    return lock;
}

u64 StagingBufferPool::Now() const noexcept {
    return clock ? clock->Now() : scheduler.CurrentTick();
}

bool StagingBufferPool::IsFree(u64 tick) const noexcept {
    if (!clock) {
        return scheduler.IsFree(tick);
    }
    return clock->IsFree(tick, [this](u64 real) { return scheduler.IsFree(real); });
}

void StagingBufferPool::EnsureStreamBuffer() {
    if (stream_buffer) {
        return;
    }
    VkBufferCreateInfo stream_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = stream_buffer_size + STREAM_BUFFER_TAIL,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    stream_buffer = memory_allocator.CreateBuffer(stream_ci, MemoryUsage::Stream);
    if (device.HasDebuggingToolAttached()) {
        stream_buffer.SetObjectNameEXT("Stream Buffer");
    }
    if (device.IsBufferDeviceAddressSupported()) {
        stream_buffer_address = device.GetLogical().GetBufferDeviceAddress(*stream_buffer);
    }
    stream_pointer = stream_buffer.Mapped();
    ASSERT_MSG(!stream_pointer.empty(), "Stream buffer must be host visible!");
}

std::optional<StagingBufferRef> StagingBufferPool::TryRequest(size_t size, MemoryUsage usage,
                                                              bool deferred) {
    if (u64{size} >= (u64{1} << 32)) {
        return std::nullopt;
    }
    const auto lock = LockSharedPool();
    if (!deferred && usage == MemoryUsage::Upload && size <= stream_ring.RegionSize()) {
        return GetStreamBuffer(size);
    }
    return GetStagingBuffer(size, usage, deferred);
}

StagingBufferRef StagingBufferPool::Request(size_t size, MemoryUsage usage, bool deferred) {
    if (std::optional<StagingBufferRef> ref = TryRequest(size, usage, deferred)) {
        return *ref;
    }
    LOG_CRITICAL(Render_Vulkan, "No memory for a {} byte staging buffer (usage {})", size,
                 static_cast<u32>(usage));
    AssertFatalImpl();
}

void StagingBufferPool::FreeDeferred(StagingBufferRef& ref) noexcept {
    const auto lock = LockSharedPool();
    std::scoped_lock cache_lock{cache_mutex};
    StagingBuffers& cache_level = GetCache(ref.usage)[ref.log2_level];
    const bool retired = cache_level.RetireDeferred(ref.index, Now());
    ASSERT(retired);
}

void StagingBufferPool::ExtendTick(u64 from_tick) noexcept {
    const auto lock = LockSharedPool();
    const u64 now = Now();
    if (now <= from_tick) {
        return;
    }
    stream_ring.ExtendTick(from_tick, now);
    std::scoped_lock cache_lock{cache_mutex};
    for (StagingBuffers& level : upload_cache) {
        for (StagingBuffer& entry : level.entries) {
            if (entry.tick >= from_tick && entry.tick < now) {
                entry.tick = now;
            }
        }
    }
}

void StagingBufferPool::TickFrame() {
    const auto lock = LockSharedPool();
    std::scoped_lock cache_lock{cache_mutex};
    current_delete_level = (current_delete_level + 1) % NUM_LEVELS;

    ReleaseCache(MemoryUsage::DeviceLocal);
    ReleaseCache(MemoryUsage::Upload);
    ReleaseCache(MemoryUsage::Download);
}

template <typename F>
auto StagingBufferPool::WithRegionFree(F&& f) const {
    if (!clock) {
        const u64 gpu_tick = scheduler.GetMasterSemaphore().KnownGpuTick();
        return f([gpu_tick](u64 tick) { return gpu_tick >= tick; });
    }
    return f([this](u64 tick) { return IsFree(tick); });
}

std::optional<StagingBufferRef> StagingBufferPool::GetStreamBuffer(size_t size) {
    EnsureStreamBuffer();
    std::optional<size_t> offset = stream_ring.TryAllocateFast(size);
    if (!offset) [[unlikely]] {
        offset = WithRegionFree(
            [&](const auto& is_free) { return stream_ring.Allocate(size, Now(), is_free); });
    }
    if (!offset) {
        return GetStagingBuffer(size, MemoryUsage::Upload, false);
    }
    const auto [epoch0, epoch1] = stream_ring.RegionEpochs(*offset, size);
    return StagingBufferRef{
        .buffer = *stream_buffer,
        .device_address = stream_buffer_address,
        .offset = static_cast<VkDeviceSize>(*offset),
        .mapped_span = stream_pointer.subspan(*offset, size),
        .usage{},
        .log2_level{},
        .index{},
        .stream_epoch0 = epoch0,
        .stream_epoch1 = epoch1,
    };
}

std::optional<StagingBufferRef> StagingBufferPool::GetStagingBuffer(size_t size, MemoryUsage usage,
                                                                    bool deferred) {
    std::scoped_lock cache_lock{cache_mutex};
    if (const std::optional<StagingBufferRef> ref = TryGetReservedBuffer(size, usage, deferred)) {
        return *ref;
    }
    return CreateStagingBuffer(size, usage, deferred);
}

std::optional<StagingBufferRef> StagingBufferPool::TryGetReservedBuffer(size_t size,
                                                                        MemoryUsage usage,
                                                                        bool deferred) {
    StagingBuffers& cache_level = GetCache(usage)[Common::Log2Ceil(size)];

    const auto is_free = [this](const StagingBuffer& entry) { return IsFree(entry.tick); };
    auto& entries = cache_level.entries;
    const auto hint_it = entries.begin() + cache_level.iterate_index;
    auto it = std::find_if(hint_it, entries.end(), is_free);
    if (it == entries.end()) {
        it = std::find_if(entries.begin(), hint_it, is_free);
        if (it == hint_it) {
            return std::nullopt;
        }
    }
    const size_t position = static_cast<size_t>(std::distance(entries.begin(), it));
    const StagingBufferRef ref = it->Ref();
    if (!deferred) {
        cache_level.iterate_index = position + 1;
        it->tick = Now();
        return ref;
    }
    cache_level.iterate_index = position;
    cache_level.deferred.emplace(it->index, std::move(*it));
    if (it != entries.end() - 1) {
        *it = std::move(entries.back());
    }
    entries.pop_back();
    return ref;
}

std::optional<StagingBufferRef> StagingBufferPool::CreateStagingBuffer(size_t size,
                                                                      MemoryUsage usage,
                                                                      bool deferred) {
    const size_t log2_size = Common::Log2Ceil<size_t>(size);
    VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = 1ULL << log2_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        buffer_ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    vk::Buffer buffer = memory_allocator.CreateBuffer(buffer_ci, usage);
    if (!buffer) {
        const std::optional<size_t> offset =
            usage != MemoryUsage::Upload || deferred
                ? std::nullopt
                : WithRegionFree([&](const auto& is_free) {
                      return stream_ring.TakeAtCursor(size, is_free);
                  });
        if (!offset) {
            return std::nullopt;
        }
        EnsureStreamBuffer();
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
            LOG_ERROR(Render_Vulkan,
                      "No memory for a {} byte upload buffer; using the stream buffer", size);
        }
        return StagingBufferRef{
            .buffer = *stream_buffer,
            .device_address = stream_buffer_address,
            .offset = static_cast<VkDeviceSize>(*offset),
            .mapped_span = stream_pointer.subspan(*offset, size),
            .usage{},
            .log2_level{},
            .index{},
        };
    }
    if (device.HasDebuggingToolAttached()) {
        ++buffer_index;
        buffer.SetObjectNameEXT(fmt::format("Staging Buffer {}", buffer_index).c_str());
    }
    const std::span<u8> mapped_span = buffer.Mapped();
    const VkDeviceAddress buffer_address =
        device.IsBufferDeviceAddressSupported()
            ? device.GetLogical().GetBufferDeviceAddress(*buffer)
            : VkDeviceAddress{};
    StagingBuffer entry{
        .buffer = std::move(buffer),
        .device_address = buffer_address,
        .mapped_span = mapped_span,
        .usage = usage,
        .log2_level = static_cast<u32>(log2_size),
        .index = unique_ids++,
        .tick = Now(),
    };
    const StagingBufferRef ref = entry.Ref();
    StagingBuffers& cache_level = GetCache(usage)[log2_size];
    if (deferred) {
        cache_level.deferred.emplace(entry.index, std::move(entry));
    } else {
        cache_level.entries.push_back(std::move(entry));
    }
    return ref;
}

StagingBufferPool::StagingBuffersCache& StagingBufferPool::GetCache(MemoryUsage usage) {
    switch (usage) {
    case MemoryUsage::DeviceLocal:
        return device_local_cache;
    case MemoryUsage::Upload:
        return upload_cache;
    case MemoryUsage::Download:
        return download_cache;
    default:
        ASSERT_MSG(false, "Invalid memory usage={}", usage);
        return upload_cache;
    }
}

u64 StagingBufferPool::CachedBytes(MemoryUsage usage) {
    const auto lock = LockSharedPool();
    std::scoped_lock cache_lock{cache_mutex};
    u64 bytes{};
    const StagingBuffersCache& cache = GetCache(usage);
    for (size_t level = 0; level < NUM_LEVELS; ++level) {
        const size_t count = cache[level].entries.size() + cache[level].deferred.size();
        if (count != 0) {
            bytes += u64{count} << level;
        }
    }
    return bytes;
}

void StagingBufferPool::ReleaseMemory() {
    const auto lock = LockSharedPool();
    ReleaseMemoryLocked();
}

void StagingBufferPool::ReleaseMemoryLocked() {
    const u64 tick = scheduler.CurrentTick();
    if (tick > 0) {
        scheduler.GetMasterSemaphore().Wait(tick - 1);
    }
    ReleaseIdleBuffers();
}

void StagingBufferPool::ReleaseIdleBuffers() {
    std::scoped_lock cache_lock{cache_mutex};
    const auto is_free = [this](u64 tick) { return IsFree(tick); };
    for (StagingBuffersCache* const cache : {&device_local_cache, &upload_cache, &download_cache}) {
        for (StagingBuffers& staging : *cache) {
            std::erase_if(staging.entries, [&is_free](const StagingBuffer& entry) {
                return is_free(entry.tick);
            });
            staging.delete_index = 0;
            staging.iterate_index = 0;
        }
    }
}

void StagingBufferPool::ReleaseCache(MemoryUsage usage) {
    ReleaseLevel(GetCache(usage), current_delete_level);
}

void StagingBufferPool::ReleaseLevel(StagingBuffersCache& cache, size_t log2) {
    constexpr size_t deletions_per_tick = 16;
    auto& staging = cache[log2];
    auto& entries = staging.entries;
    const size_t old_size = entries.size();

    constexpr size_t KeepMaxLog2 = 25;
    constexpr size_t KeepPerLevel = 2;
    if (&cache == &upload_cache && log2 <= KeepMaxLog2) {
        size_t idle = 0;
        std::erase_if(entries, [this, &idle](const StagingBuffer& entry) {
            return IsFree(entry.tick) && ++idle > KeepPerLevel;
        });
        staging.delete_index = 0;
        if (staging.iterate_index > entries.size()) {
            staging.iterate_index = 0;
        }
        return;
    }

    const auto is_deletable = [this](const StagingBuffer& entry) {
        return IsFree(entry.tick);
    };
    const size_t begin_offset = (std::min)(staging.delete_index, old_size);
    const size_t end_offset = (std::min)(begin_offset + deletions_per_tick, old_size);
    const auto begin = entries.begin() + begin_offset;
    const auto end = entries.begin() + end_offset;
    entries.erase(std::remove_if(begin, end, is_deletable), end);

    const size_t new_size = entries.size();
    staging.delete_index += deletions_per_tick;
    if (staging.delete_index >= new_size) {
        staging.delete_index = 0;
    }
    if (staging.iterate_index > new_size) {
        staging.iterate_index = 0;
    }
}

}
