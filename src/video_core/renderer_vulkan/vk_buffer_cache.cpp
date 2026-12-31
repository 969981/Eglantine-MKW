// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <array>
#include <cstring>
#include <cstdlib>
#include <span>
#include <vector>

#include "common/scope_exit.h"
#include "common/switches.h"
#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_gpu_pass_timer.h"
#include "video_core/renderer_vulkan/vertex_repack.h"

#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/texture_cache/util.h"

namespace Vulkan {
namespace {
VkBufferCopy MakeBufferCopy(const VideoCommon::BufferCopy& copy) {
    return VkBufferCopy{
        .srcOffset = copy.src_offset,
        .dstOffset = copy.dst_offset,
        .size = copy.size,
    };
}

VkIndexType IndexTypeFromNumElements(const Device& device, u32 num_elements) {
    if (num_elements <= 0xff && device.IsExtIndexTypeUint8Supported()) {
        return VK_INDEX_TYPE_UINT8_EXT;
    }
    if (num_elements <= 0xffff) {
        return VK_INDEX_TYPE_UINT16;
    }
    return VK_INDEX_TYPE_UINT32;
}

size_t BytesPerIndex(VkIndexType index_type) {
    switch (index_type) {
    case VK_INDEX_TYPE_UINT8_EXT:
        return 1;
    case VK_INDEX_TYPE_UINT16:
        return 2;
    case VK_INDEX_TYPE_UINT32:
        return 4;
    default:
        ASSERT_MSG(false, "Invalid index type={}", index_type);
        return 1;
    }
}

vk::Buffer CreateBuffer(const Device& device, const MemoryAllocator& memory_allocator, u64 size,
                        VkDeviceSize sparse_alignment) {
    VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (device.IsExtTransformFeedbackSupported()) {
        flags |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsExtConditionalRendering()) {
        flags |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        flags |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    const VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = size,
        .usage = flags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (sparse_alignment > 1) {
        return memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal, sparse_alignment);
    }
    return memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
}
}

Buffer::Buffer(BufferCacheRuntime& runtime, VideoCommon::NullBufferParams null_params)
    : VideoCommon::BufferBase(null_params), scheduler{&runtime.scheduler},
      arena{&runtime.arena}, tracker{4096}, pass_tracker{4096} {
    if (runtime.device.HasNullDescriptor()) {
        return;
    }
    device = &runtime.device;
    buffer = runtime.CreateNullBuffer();
    is_null = true;
    if (device->IsBufferDeviceAddressSupported()) {
        device_address = device->GetLogical().GetBufferDeviceAddress(*buffer);
    }
}

bool Buffer::IsRegionUsed(u64 offset, u64 size) const noexcept {
    return curr_whole_used || (tracker_dirty && tracker.IsUsed(offset, size)) ||
           (prev_usage_tick != 0 &&
            (prev_whole_used || (prev_tracker_dirty && prev_tracker.IsUsed(offset, size))));
}

void Buffer::RollUsageTick(u64 now) noexcept {
    if (last_usage_tick == 0 || last_usage_tick == now) {
        return;
    }
    const auto is_free = [this](u64 tick) { return arena ? arena->IsFree(tick) : scheduler->IsFree(tick); };
    if (is_free(last_usage_tick)) {
        if (tracker_dirty) {
            tracker.Reset();
            tracker_dirty = false;
        }
        curr_whole_used = false;
        last_tracked_offset[0] = ~u64{0};
        last_tracked_offset[1] = ~u64{0};
        last_tracked_size[0] = 0;
        last_tracked_size[1] = 0;
        if (prev_usage_tick != 0) {
            if (prev_tracker_dirty) {
                prev_tracker.Reset();
                prev_tracker_dirty = false;
            }
            prev_whole_used = false;
            prev_usage_tick = 0;
        }
    } else {
        if (prev_usage_tick != 0 && is_free(prev_usage_tick)) {
            if (prev_tracker_dirty) {
                prev_tracker.Reset();
                prev_tracker_dirty = false;
            }
            prev_whole_used = false;
            prev_usage_tick = 0;
        }
        if (prev_usage_tick == 0) {
            if (tracker_dirty) {
                prev_tracker.EnsureSize((std::max<size_t>)(SizeBytes(), 4096));
                std::swap(tracker, prev_tracker);
                prev_tracker_dirty = true;
                tracker_dirty = false;
            }
            prev_whole_used = curr_whole_used;
            curr_whole_used = false;
            last_tracked_offset[0] = ~u64{0};
            last_tracked_offset[1] = ~u64{0};
            last_tracked_size[0] = 0;
            last_tracked_size[1] = 0;
            prev_usage_tick = last_usage_tick;
        }
    }
}

void Buffer::MarkUsageWhole(u64 now) noexcept {
    RollUsageTick(now);
    curr_whole_used = true;
    last_usage_tick = now;
    if (!has_usage_tracking) {
        has_usage_tracking = true;
    }
}

void Buffer::MarkUsageSlow(u64 offset, u64 size, u64 now) noexcept {
    RollUsageTick(now);
    tracker.EnsureSize((std::max<size_t>)(SizeBytes(), 4096));
    tracker.Track(offset, size);
    tracker_dirty = true;
    last_tracked_offset[1] = last_tracked_offset[0];
    last_tracked_size[1] = last_tracked_size[0];
    last_tracked_offset[0] = offset;
    last_tracked_size[0] = size;
    last_usage_tick = now;
    if (!has_usage_tracking) {
        has_usage_tracking = true;
    }
}

void Buffer::MarkUsage(u64 offset, u64 size) noexcept {
    const u64 now = arena != nullptr ? arena->Now() : scheduler->CurrentTick();
    const u64 epoch = scheduler->PassEpoch();
    if (now == last_mark_tick && epoch == last_mark_epoch && offset == last_mark_offset &&
        size == last_mark_size) [[likely]] {
        return;
    }
    last_mark_tick = now;
    last_mark_epoch = epoch;
    last_mark_offset = offset;
    last_mark_size = size;
    if (epoch != pass_epoch) {
        pass_tracker.Reset();
        pass_epoch = epoch;
    }
    pass_tracker.Track(offset, size);

    constexpr u64 FineUsageWindow = 64;
    if (last_upload_tick == 0 || now - last_upload_tick > FineUsageWindow) [[likely]] {
        if (has_usage_tracking && curr_whole_used) [[likely]] {
            if (last_usage_tick == now) [[likely]] {
                return;
            }
            if (!(arena ? arena->IsFree(last_usage_tick) : scheduler->IsFree(last_usage_tick))) [[likely]] {
                last_usage_tick = now;
                return;
            }
        }
        MarkUsageWhole(now);
        return;
    }
    if (has_usage_tracking) [[likely]] {
        if (last_usage_tick == now) [[likely]] {
            if ((offset == last_tracked_offset[0] && size == last_tracked_size[0]) ||
                (offset == last_tracked_offset[1] && size == last_tracked_size[1])) [[likely]] {
                return;
            }
            tracker.Track(offset, size);
            tracker_dirty = true;
            last_tracked_offset[1] = last_tracked_offset[0];
            last_tracked_size[1] = last_tracked_size[0];
            last_tracked_offset[0] = offset;
            last_tracked_size[0] = size;
            return;
        }
        if (!(arena ? arena->IsFree(last_usage_tick) : scheduler->IsFree(last_usage_tick))) [[likely]] {
            RollUsageTick(now);
            tracker.Track(offset, size);
            tracker_dirty = true;
            last_tracked_offset[1] = last_tracked_offset[0];
            last_tracked_size[1] = last_tracked_size[0];
            last_tracked_offset[0] = offset;
            last_tracked_size[0] = size;
            last_usage_tick = now;
            return;
        }
    }
    MarkUsageSlow(offset, size, now);
}

void Buffer::ResetUsageTracking() noexcept {
    if (tracker_dirty) {
        tracker.Reset();
        tracker_dirty = false;
    }
    if (prev_tracker_dirty) {
        prev_tracker.Reset();
        prev_tracker_dirty = false;
    }
    curr_whole_used = false;
    prev_whole_used = false;
    last_usage_tick = 0;
    prev_usage_tick = 0;
    last_tracked_offset[0] = ~u64{0};
    last_tracked_offset[1] = ~u64{0};
    last_tracked_size[0] = 0;
    last_tracked_size[1] = 0;
    last_mark_tick = ~u64{0};
    has_usage_tracking = false;
    ++usage_serial;
}

void Buffer::NoteUpload() noexcept {
    last_upload_tick = arena ? arena->Now() : scheduler->CurrentTick();
}

bool Buffer::IsRegionUsedInPass(u64 offset, u64 size) const noexcept {
    if (scheduler->PassEpoch() != pass_epoch) {
        return false;
    }
    return pass_tracker.IsUsed(offset, size);
}

Buffer::Buffer(BufferCacheRuntime& runtime, DAddr cpu_addr_, u64 size_bytes_,
               bool sparse_compatible_)
    : VideoCommon::BufferBase(cpu_addr_, size_bytes_), device{&runtime.device},
      scheduler{&runtime.scheduler}, arena{&runtime.arena},
      buffer{CreateBuffer(*device, runtime.memory_allocator, SizeBytes(),
                          runtime.SparseAlignmentFor(sparse_compatible_))},
      tracker{SizeBytes()}, pass_tracker{SizeBytes()} {
    sparse_compatible = sparse_compatible_;
    if (runtime.device.HasDebuggingToolAttached()) {
        buffer.SetObjectNameEXT(fmt::format("Buffer {:#x}", CpuAddr()).c_str());
    }
    if (device->IsBufferDeviceAddressSupported()) {
        device_address = device->GetLogical().GetBufferDeviceAddress(*buffer);
    }
}

VkBufferView Buffer::View(u32 offset, u32 size, VideoCore::Surface::PixelFormat format) {
    if (!device) {
        return VK_NULL_HANDLE;
    } else if (is_null) {
        offset = 0;
        size = 0;
    }
    const auto it{std::ranges::find_if(views, [offset, size, format](const BufferView& view) {
        return offset == view.offset && size == view.size && format == view.format;
    })};
    if (it != views.end()) {
        return *it->handle;
    }
    views.push_back({
        .offset = offset,
        .size = size,
        .format = format,
        .handle = device->GetLogical().CreateBufferView({
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .buffer = *buffer,
            .format = MaxwellToVK::SurfaceFormat(*device, FormatType::Buffer, false, format).format,
            .offset = offset,
            .range = size,
        }),
    });
    return *views.back().handle;
}

class QuadIndexBuffer {
public:
    QuadIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                    Scheduler& scheduler_, StagingBufferPool& staging_pool_, BufferArena& arena_,
                    u32 vertex_step_, bool provoke_last_)
        : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
          staging_pool{staging_pool_}, arena{arena_}, vertex_step{vertex_step_},
          provoke_last{provoke_last_} {}

    virtual ~QuadIndexBuffer() = default;

    [[nodiscard]] bool HasCapacity(u32 required_indices) const noexcept {
        return buffer && required_indices <= num_indices;
    }

    void UpdateBuffer(u32 num_indices_) {
        while (!retired_buffers.empty() && scheduler.IsFree(retired_buffers.front().first)) {
            retired_buffers.erase(retired_buffers.begin());
        }
        if (num_indices_ <= num_indices) {
            return;
        }

        if (buffer) {
            retired_buffers.emplace_back(scheduler.CurrentTick(), std::move(buffer));
        }

        num_indices = (std::max)(num_indices_, num_indices + num_indices / 2);
        index_type = IndexTypeFromNumElements(device, num_indices);

        const u32 num_quads = GetQuadsNum(num_indices);
        const u32 num_triangle_indices = num_quads * 6;
        const size_t bytes_per_index = BytesPerIndex(index_type);
        const size_t size_bytes = num_triangle_indices * bytes_per_index * vertex_step;
        const VkBufferCreateInfo buffer_ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = size_bytes,
            .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        };
        buffer = memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
        if (device.HasDebuggingToolAttached()) {
            buffer.SetObjectNameEXT("Quad LUT");
        }

        const bool host_visible = buffer.IsHostVisible();
        const StagingBufferRef staging = [&] {
            if (host_visible) {
                return StagingBufferRef{};
            }
            return staging_pool.Request(size_bytes, MemoryUsage::Upload);
        }();

        u8* staging_data = host_visible ? buffer.Mapped().data() : staging.mapped_span.data();
        const size_t quad_size = bytes_per_index * 6;

        for (u32 first = 0; first < vertex_step; ++first) {
            for (u32 quad = 0; quad < num_quads; ++quad) {
                MakeAndUpdateIndices(staging_data, quad_size, quad, first);
                staging_data += quad_size;
            }
        }

        if (!host_visible) {
            arena.OutsideRenderPass();
            arena.IndexTable(staging.buffer, staging.offset, *buffer, size_bytes);
        } else {
            buffer.Flush();
        }
    }

    void BindBuffer(u32 first) {
        const VkIndexType index_type_ = index_type;
        const size_t sub_first_offset =
            static_cast<size_t>(first % vertex_step) * GetQuadsNum(num_indices);
        const size_t offset =
            (sub_first_offset + first / vertex_step) * 6ULL * BytesPerIndex(index_type);
        arena.BindIndex(*buffer, offset, index_type_, false);
    }

protected:
    virtual u32 GetQuadsNum(u32 num_indices) const = 0;

    virtual void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) = 0;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;
    BufferArena& arena;
    const u32 vertex_step;
    const bool provoke_last;

    vk::Buffer buffer{};
    std::vector<std::pair<u64, vk::Buffer>> retired_buffers;
    MemoryCommit memory_commit{};
    VkIndexType index_type{};
    u32 num_indices = 0;
};

class QuadArrayIndexBuffer : public QuadIndexBuffer {
public:
    QuadArrayIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                         BufferArena& arena_, bool provoke_last_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_, arena_, 4,
                          provoke_last_) {}

    ~QuadArrayIndexBuffer() = default;

private:
    u32 GetQuadsNum(u32 num_indices_) const override {
        return num_indices_ / 4;
    }

    template <typename T>
    std::array<T, 6> MakeIndices(u32 quad, u32 first) const {
        auto indices = provoke_last ? std::array<T, 6>{3, 0, 1, 3, 1, 2}
                                    : std::array<T, 6>{0, 1, 2, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 4);
        }
        return indices;
    }

    void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<u8>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<u16>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<u32>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

class QuadStripIndexBuffer : public QuadIndexBuffer {
public:
    QuadStripIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                         BufferArena& arena_, bool provoke_last_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_, arena_, 2,
                          provoke_last_) {}

    ~QuadStripIndexBuffer() = default;

private:
    u32 GetQuadsNum(u32 num_indices_) const override {
        return num_indices_ >= 4 ? (num_indices_ - 2) / 2 : 0;
    }

    template <typename T>
    std::array<T, 6> MakeIndices(u32 quad, u32 first) const {
        auto indices = provoke_last ? std::array<T, 6>{3, 1, 0, 3, 0, 2}
                                    : std::array<T, 6>{0, 3, 1, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 2);
        }
        return indices;
    }

    void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<u8>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<u16>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<u32>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

BufferCacheRuntime::BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_allocator_,
                                       Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                       GuestDescriptorQueue& guest_descriptor_queue_,
                                       ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                       DescriptorPool& descriptor_pool)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      master_semaphore{scheduler_.GetMasterSemaphore()}, staging_pool{staging_pool_},
      host_importer{device_, scheduler_.GetMasterSemaphore().HostImportWarmup()},
      guest_descriptor_queue{&guest_descriptor_queue_}, arena{device_, scheduler_},
      quad_index_pass(device, scheduler, descriptor_pool, staging_pool,
                      compute_pass_descriptor_queue),
      multi_range_buffers(device_) {
    const VkDriverIdKHR driver_id = device.GetDriverID();
    const bool enable_vertex_repack = VertexRepackEnabled();
    LOG_INFO(Render_Vulkan, "69-byte vertex layout repacking {} ({})",
             enable_vertex_repack ? "enabled" : "disabled",
             "portable Vulkan layout fallback");
    static_vertex_repack =
        StaticVertexRepackEnabled(device.GetMinVertexInputBindingStrideAlignment());
    LOG_INFO(Render_Vulkan, "Vertex repacking without dynamic vertex input {}",
             static_vertex_repack ? "enabled" : "disabled");
    if (enable_vertex_repack) {
        vertex_repack_pass = std::make_unique<VertexRepackPass>(
            device, scheduler, descriptor_pool, staging_pool, compute_pass_descriptor_queue);
    }
    limit_dynamic_storage_buffers = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY ||
                                    driver_id == VK_DRIVER_ID_ARM_PROPRIETARY;
    if (limit_dynamic_storage_buffers) {
        max_dynamic_storage_buffers = device.GetMaxDescriptorSetStorageBuffersDynamic();
    }    
    if (device.SupportsUint8Indices()) {
        uint8_pass = std::make_unique<Uint8Pass>(device, scheduler, descriptor_pool, staging_pool,
                                                 compute_pass_descriptor_queue);
    }
    if (scheduler.BufferArenaEnabled()) {
        upload_pool = std::make_unique<StagingBufferPool>(device, memory_allocator_, scheduler,
                                                          arena.Clock(), 2);
        render_uniform_pool = std::make_unique<StagingBufferPool>(
            device, memory_allocator_, scheduler, nullptr, 4);
        render_inline_ring = std::make_unique<u8[]>(RenderInlineRingBytes);
    }
    for (const bool provoke_last : {false, true}) {
        quad_array_index_buffers[provoke_last] = std::make_shared<QuadArrayIndexBuffer>(
            device, memory_allocator_, scheduler, staging_pool, arena, provoke_last);
        quad_strip_index_buffers[provoke_last] = std::make_shared<QuadStripIndexBuffer>(
            device, memory_allocator_, scheduler, staging_pool, arena, provoke_last);
    }
}

u32 BufferCacheRuntime::SetVertexRepackLayout(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            bool dynamic_input, bool state_dirty) {
    const u32 old_mask = vertex_repack_mask;
    if (!state_dirty && dynamic_input && vertex_repack_layout_valid &&
        dynamic_input == vertex_repack_dynamic_input) {
        return 0;
    }
    vertex_repack_layout_valid = true;
    vertex_repack_dynamic_input = dynamic_input;
    const bool input_supported = VertexRepackInputSupported(dynamic_input, static_vertex_repack);
    vertex_repack_mask = vertex_repack_pass && input_supported ? VertexRepackMask(regs) : 0;
    if (vertex_repack_mask != old_mask) {
        LOG_DEBUG(Render_Vulkan, "Vertex repack selection: mask={:#x}, dynamic_input={}",
                  vertex_repack_mask, dynamic_input);
    }
    return old_mask ^ vertex_repack_mask;
}

StagingBufferRef BufferCacheRuntime::UploadStagingBuffer(size_t size) {
    return UploadPool().Request(size, MemoryUsage::Upload);
}

StagingBufferRef BufferCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging_pool.Request(size, MemoryUsage::Download, deferred);
}

VkFormat BufferCacheRuntime::TexelBufferFormat(VideoCore::Surface::PixelFormat format) const {
    return MaxwellToVK::SurfaceFormat(device, FormatType::Buffer, false, format).format;
}

void BufferCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) {
    staging_pool.FreeDeferred(ref);
}

u64 BufferCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

u64 BufferCacheRuntime::GetDeviceMemoryUsage() const {
    return device.GetDeviceMemoryUsage();
}

bool BufferCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

u32 BufferCacheRuntime::GetUniformBufferAlignment() const {
    return static_cast<u32>(device.GetUniformBufferAlignment());
}

u32 BufferCacheRuntime::GetStorageBufferAlignment() const {
    return static_cast<u32>(device.GetStorageBufferAlignment());
}

u64 BufferCacheRuntime::GetMaxStorageBufferRange() const {
    return device.GetMaxStorageBufferRange();
}

void BufferCacheRuntime::TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept {
    multi_range_buffers.TickFrame(scheduler);
    arena.TickFrame();
    if (upload_pool) {
        upload_pool->TickFrame();
    }
    for (auto it = slot_buffers.begin(); it != slot_buffers.end(); it++) {
        if (it->LastUsageTick() != 0 && arena.IsFree(it->LastUsageTick())) {
            it->ResetUsageTracking();
        }
    }
}

void BufferCacheRuntime::TickFrameRender() {
    if (render_uniform_pool) {
        render_uniform_pool->TickFrame();
    }
}

void BufferCacheRuntime::ExtendRenderUniformsTick(u64 from_tick) noexcept {
    if (render_uniform_pool) {
        render_uniform_pool->ExtendTick(from_tick);
    }
}

void BufferCacheRuntime::ResolveDeferredUniforms(
    size_t channel_id, std::span<const VideoCommon::DeferredStreamUniform> uniforms,
    std::span<DescriptorUpdateEntry> entries, bool use_descriptor_buffer,
    Tegra::MaxwellDeviceMemoryManager& device_memory, std::span<const u8> inline_data) {
    struct RenderUniformRuntime {
        using StreamUniformRef = BufferCacheRuntime::StreamUniformRef;
        StagingBufferPool& pool;
        const MasterSemaphore& master_semaphore;
        bool use_descriptor_buffer;
        DescriptorUpdateEntry* target_entry{};
        StreamUniformRef last_ref{};

        [[nodiscard]] u64 CurrentTick() const noexcept {
            return master_semaphore.CurrentTick();
        }
        [[nodiscard]] bool IsStreamUniformAlive(const StreamUniformRef& ref) const noexcept {
            if (ref.stream_epoch0 != 0) [[likely]] {
                return pool.IsStreamRangeReusable(ref.offset, ref.alloc_size, ref.stream_epoch0,
                                                  ref.stream_epoch1);
            }
            return false;
        }
        [[nodiscard]] StreamUniformRef LastStreamUniformRef() const noexcept {
            return last_ref;
        }
        void WriteEntry(const StreamUniformRef& ref, u32 size) noexcept {
            if (!use_descriptor_buffer) {
                *target_entry = VkDescriptorBufferInfo{
                    .buffer = ref.buffer,
                    .offset = ref.offset,
                    .range = size,
                };
            } else {
                *target_entry = DescriptorAddress{
                    .address = ref.device_address == 0 ? 0 : ref.device_address + ref.offset,
                    .range = ref.device_address == 0 ? VK_WHOLE_SIZE : size,
                    .format = VK_FORMAT_UNDEFINED,
                };
            }
        }
        std::span<u8> BindMappedUniformBuffer(size_t, u32, u32 size) {
            const StagingBufferRef ref = pool.Request(size, MemoryUsage::Upload);
            last_ref = StreamUniformRef{
                .buffer = ref.buffer,
                .device_address = ref.device_address,
                .offset = static_cast<u32>(ref.offset),
                .alloc_size = size,
                .stream_epoch0 = ref.stream_epoch0,
                .stream_epoch1 = ref.stream_epoch1,
                .mapped = ref.mapped_span.data(),
            };
            WriteEntry(last_ref, size);
            return ref.mapped_span;
        }
        void RebindStreamUniform(const StreamUniformRef& ref, u32 size) {
            if (ref.stream_epoch0 != 0) [[likely]] {
                pool.TouchStreamRange(ref.offset, ref.alloc_size);
            }
            WriteEntry(ref, size);
        }
    };

    StagingBufferPool& pool = *render_uniform_pool;
    RenderUniformRuntime render_runtime{pool, master_semaphore, use_descriptor_buffer};
    const auto source_of = [&](const VideoCommon::DeferredStreamUniform& u) -> const u8* {
        if ((u.device_addr >> 63) != 0) {
            const u64 offset = u.device_addr & 0x7FFFFFFFULL;
            if (offset + u.size > inline_data.size()) [[unlikely]] {
                return nullptr;
            }
            return inline_data.data() + offset;
        }
        if (const u8* const direct = device_memory.GetSpan(u.device_addr, u.size)) [[likely]] {
            return direct;
        }
        if (render_large_scratch.size() < u.size) {
            render_large_scratch.resize(u.size);
        }
        device_memory.ReadBlockUnsafe(u.device_addr, render_large_scratch.data(), u.size);
        return render_large_scratch.data();
    };
    if (VideoCommon::UniformStreamReuseEnabled()) [[likely]] {
        RenderUniformReuse* reuse = last_render_reuse;
        if (channel_id != last_render_reuse_channel || reuse == nullptr) [[unlikely]] {
            auto& ptr = render_uniform_reuse[channel_id];
            if (!ptr) {
                ptr = std::make_unique<RenderUniformReuse>();
            }
            reuse = ptr.get();
            last_render_reuse_channel = channel_id;
            last_render_reuse = reuse;
        }
        for (const auto& u : uniforms) {
            if (u.size == 0 || u.entry_index >= entries.size()) [[unlikely]] {
                continue;
            }
            render_runtime.target_entry = &entries[u.entry_index];
            const u8* const src = source_of(u);
            if (src == nullptr) [[unlikely]] {
                render_runtime.WriteEntry(StreamUniformRef{}, u.size);
                continue;
            }
            if (u.stage < RenderUniformReuse::NumStages &&
                u.slot < RenderUniformReuse::NumSlots &&
                u.size <= RenderUniformReuse::MaxBytes) [[likely]] {
                auto& slot = reuse->slots[u.stage][u.slot];
                const bool same_bytes = slot.size == u.size &&
                                        VideoCommon::BufferBytesEqual(slot.bytes.data(), src, u.size);
                const bool same_tick =
                    same_bytes && slot.tick == render_runtime.CurrentTick() &&
                    render_runtime.IsStreamUniformAlive(slot.ref);
                if (same_tick) [[likely]] {
                    slot.misses = 0;
                    slot.cooldown = 0;
                    render_runtime.RebindStreamUniform(slot.ref, u.size);
                    continue;
                }
                if (same_bytes) {
                    slot.misses = 0;
                }
                const std::span<u8> span =
                    render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
                std::memcpy(span.data(), src, u.size);
                slot.ref = render_runtime.LastStreamUniformRef();
                slot.tick = render_runtime.CurrentTick();
                slot.size = u.size;
                slot.misses = 0;
                slot.cooldown = 0;
                std::memcpy(slot.bytes.data(), src, u.size);
                continue;
            }
            const std::span<u8> span = render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
            std::memcpy(span.data(), src, u.size);
        }
        return;
    }
    for (const auto& u : uniforms) {
        if (u.size == 0 || u.entry_index >= entries.size()) [[unlikely]] {
            continue;
        }
        render_runtime.target_entry = &entries[u.entry_index];
        const u8* const src = source_of(u);
        if (src == nullptr) [[unlikely]] {
            render_runtime.WriteEntry(StreamUniformRef{}, u.size);
            continue;
        }
        const std::span<u8> span = render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
        std::memcpy(span.data(), src, u.size);
    }
}

const u8* BufferCacheRuntime::LookupRenderGpuPageHost(const Tegra::MemoryManager& mem,
                                                      GPUVAddr gpu_page) noexcept {
    const u64 serial = mem.GetMapSerial();
    if (render_page_memo.memory != &mem || render_page_memo.serial != serial) [[unlikely]] {
        render_page_memo.memory = &mem;
        render_page_memo.serial = serial;
        render_page_memo.gpu_pages.fill(~GPUVAddr{0});
        render_page_memo.cursor = 0;
    }
    for (size_t i = 0; i < RenderPageMemo::Slots; ++i) {
        if (render_page_memo.gpu_pages[i] == gpu_page) [[likely]] {
            return render_page_memo.host_ptrs[i];
        }
    }
    const auto dev = mem.GpuToCpuAddress(gpu_page);
    const u8* const ptr = dev ? mem.DeviceMemory().template GetPointer<u8>(*dev) : nullptr;
    const size_t slot = render_page_memo.cursor++ & (RenderPageMemo::Slots - 1);
    render_page_memo.gpu_pages[slot] = gpu_page;
    render_page_memo.host_ptrs[slot] = ptr;
    return ptr;
}

bool BufferCacheRuntime::IsFree(u64 tick) {
    return scheduler.IsFree(tick);
}

void BufferCacheRuntime::Wait(u64 tick) {
    scheduler.Wait(tick);
}

void BufferCacheRuntime::WaitSubmittedTick(u64 tick) {
    auto& master = scheduler.GetMasterSemaphore();
    if (master.IsFree(tick)) {
        return;
    }
    static const bool stats = [] {
        const char* value = Common::Switch::Get("EDEN_NX2_LIST_COPY_STATS");
        return value != nullptr && value[0] == '1';
    }();
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = stats ? Clock::now() : Clock::time_point{};
    const bool submitted_at_start = stats && scheduler.IsSubmitted(tick);
    const u64 in_flight = stats ? master.CurrentTick() - (std::min)(master.CurrentTick(),
                                                                     master.KnownGpuTick() + 1)
                                : 0;
    const u64 ahead = stats && tick > master.KnownGpuTick() ? tick - master.KnownGpuTick() : 0;
    Clock::time_point submitted = start;
    SCOPE_EXIT {
        if (stats) {
            const Clock::time_point done = Clock::now();
            static u64 waits{}, already{}, submit_ns{}, gpu_ns{}, flight{}, ticks_ahead{};
            ++waits;
            already += submitted_at_start;
            submit_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(submitted - start).count();
            gpu_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(done - submitted).count();
            flight += in_flight;
            ticks_ahead += ahead;
            if ((waits % 2000) == 0) {
                LOG_INFO(Render_Vulkan,
                         "nx2 list copy waits: {} waits, {} already submitted; mean {:.3f} ms "
                         "until submitted, {:.3f} ms GPU after; {:.2f} submissions in flight, "
                         "{:.2f} ticks to the copy's",
                         waits, already, submit_ns / 1e6 / waits, gpu_ns / 1e6 / waits,
                         static_cast<double>(flight) / waits,
                         static_cast<double>(ticks_ahead) / waits);
            }
        }
    };
    if (!scheduler.IsSubmitted(tick) && VideoCommon::GpuSplit::Get().Active() &&
        !VideoCommon::GpuSplit::OnBackThread() && !scheduler.WaitSubmitted(tick)) {
        submitted = stats ? Clock::now() : submitted;
        scheduler.Wait(tick);
        return;
    }
    submitted = stats ? Clock::now() : submitted;
    master.Wait(tick);
}

void BufferCacheRuntime::Finish() {
    const BufferArena::ImmediateScope immediate{arena};
    scheduler.Finish();
}

namespace {
bool UploadHoistEnabled() {
    static const bool enabled = [] {
        const char* value = Common::Switch::Get("EDEN_NX2_UPLOAD_HOIST");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}
}

bool BufferCacheRuntime::CanReorderUpload(Buffer& buffer,
                                          std::span<const VideoCommon::BufferCopy> copies) {
    if (Settings::values.disable_buffer_reorder) {
        return false;
    }
    buffer.NoteUpload();
    const bool can_use_upload_cmdbuf =
        std::ranges::all_of(copies, [&](const VideoCommon::BufferCopy& copy) {
            return !buffer.IsRegionUsed(copy.dst_offset, copy.size);
        });
    hoist_next_upload = false;
    if (BufferArena::Collecting()) {
        return can_use_upload_cmdbuf;
    }
    if (!scheduler.HasActiveRenderPassNoJoin()) {
        for (const VideoCommon::BufferCopy& copy : copies) {
            buffer.MarkUsage(copy.dst_offset, copy.size);
        }
        return false;
    }
    if (!can_use_upload_cmdbuf && UploadHoistEnabled() && scheduler.CanHoistUpload() &&
        std::ranges::none_of(copies, [&](const VideoCommon::BufferCopy& copy) {
            return buffer.IsRegionUsedInPass(copy.dst_offset, copy.size);
        })) {
        hoist_next_upload = true;
        for (const VideoCommon::BufferCopy& copy : copies) {
            buffer.MarkUsage(copy.dst_offset, copy.size);
        }
    }
    return can_use_upload_cmdbuf;
}

void BufferCacheRuntime::CopyBuffer(VkBuffer dst_buffer, VkBuffer src_buffer,
                                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                                    bool can_reorder_upload) {
    if (dst_buffer == VK_NULL_HANDLE || src_buffer == VK_NULL_HANDLE) {
        return;
    }
    boost::container::small_vector<VkBufferCopy, 8> vk_copies(copies.size());
    std::ranges::transform(copies, vk_copies.begin(), MakeBufferCopy);
    const std::span<const VkBufferCopy> span{vk_copies.data(), vk_copies.size()};
    const bool stream = src_buffer == UploadPool().StreamBuf();
    if (stream && can_reorder_upload) {
        arena.Copy(src_buffer, dst_buffer, span, BufferArena::CopyMode::UploadBuffer, false);
        return;
    }
    if (std::exchange(hoist_next_upload, false) && stream && scheduler.CanHoistUpload()) {
        const auto gpu_time = scheduler.ScopedGpuTime(GpuTime::BufferCopy);
        scheduler.RecordBeforeRenderPass(
            Scheduler::PrePassStage::Upload,
            [src_buffer, dst_buffer, vk_copies](vk::CommandBuffer cmdbuf) {
                cmdbuf.CopyBuffer(src_buffer, dst_buffer, vk_copies);
            });
        return;
    }
    arena.OutsideRenderPass();
    const bool batched =
        barrier && !vk_copies.empty() &&
        (stream || VideoCommon::Nx2GpuSide::On(VideoCommon::Nx2GpuSide::Opt::CopyBatch));
    arena.Copy(src_buffer, dst_buffer, span,
               batched ? BufferArena::CopyMode::Batched : BufferArena::CopyMode::Plain, barrier);
}

bool BufferCacheRuntime::CanBatchListPageCopies() const noexcept {
    return VideoCommon::GpuSplit::OnBackThread() && !scheduler.BufferArenaEnabled();
}

u64 BufferCacheRuntime::CopyListPageBatch(
    std::vector<VideoCommon::Nx2ListPageCopy<VkBuffer>> copies) {
    if (copies.empty()) {
        return 0;
    }
    const std::span records{copies};
    scheduler.Record([batch = std::move(copies)](vk::CommandBuffer cmdbuf) {
        for (const auto& copy : batch) {
            if (!copy.superseded) {
                const VkBufferCopy region = MakeBufferCopy(copy.region);
                cmdbuf.CopyBuffer(copy.src, copy.dst, region);
            }
        }
    });
    const u64 chunk = scheduler.RecordingChunk();
    return VideoCommon::MarkNx2ListPageCopies(records, chunk);
}

void BufferCacheRuntime::PreCopyBarrier() {
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::PreCopy);
}

void BufferCacheRuntime::PostCopyBarrier() {
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::PostCopy);
}

void BufferCacheRuntime::ClearBuffer(VkBuffer dest_buffer, u32 offset, size_t size, u32 value) {
    if (dest_buffer == VK_NULL_HANDLE) {
        return;
    }
    arena.OutsideRenderPass();
    arena.Clear(dest_buffer, offset, size, value);
}

bool BufferCacheRuntime::BindMultiRangeStorageBuffer(u64 key, bool is_written) {
    if (multi_range_sources.empty() || multi_range_total == 0) {
        return false;
    }
    const MultiRangeRef ref = multi_range_buffers.Get(device, scheduler, memory_allocator, key,
                                                     multi_range_sources, multi_range_total);
    if (ref.handle == VK_NULL_HANDLE) {
        return false;
    }
    if (is_written && !ref.sparse) {
        return false;
    }
    if (ref.needs_gather) {
        PreCopyBarrier();
        VkDeviceSize dst_offset = 0;
        for (const MultiRangeSource& source : multi_range_sources) {
            const std::array<VideoCommon::BufferCopy, 1> copy{VideoCommon::BufferCopy{
                .src_offset = u64(source.offset),
                .dst_offset = u64(dst_offset),
                .size = size_t(source.size),
            }};
            CopyBuffer(ref.handle, source.handle, copy, false);
            dst_offset += source.size;
        }
        PostCopyBarrier();
        multi_range_buffers.MarkGathered(key);
    }
    guest_descriptor_queue->AddBuffer(ref.handle, ref.address, 0, ref.size);
    return true;
}

void BufferCacheRuntime::BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format,
                                         u32 first_index, u32 num_indices, VkBuffer buffer,
                                         u32 offset, [[maybe_unused]] u32 size, bool provoke_last) {
    const bool check_rebind =
        VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::IndexRebind) &&
        !VideoCommon::Nx2Perf::Verify();
    if (check_rebind && bound_index_valid &&
        scheduler.RecordingEpoch() == bound_index_epoch && topology == bound_index_topology &&
        index_format == bound_index_format && first_index == bound_index_first &&
        num_indices == bound_index_num && buffer == bound_index_source &&
        offset == bound_index_source_offset && provoke_last == bound_index_provoke_last) {
        return;
    }
    VkIndexType vk_index_type = MaxwellToVK::IndexFormat(index_format);
    VkDeviceSize vk_offset = offset;
    VkBuffer vk_buffer = buffer;
    if (topology == PrimitiveTopology::Quads || topology == PrimitiveTopology::QuadStrip) {
        vk_index_type = VK_INDEX_TYPE_UINT32;
        const BufferArena::ImmediateScope immediate{arena};
        std::tie(vk_buffer, vk_offset) =
            quad_index_pass.Assemble(index_format, num_indices, first_index, buffer, offset,
                                     topology == PrimitiveTopology::QuadStrip, provoke_last);
    } else if (vk_index_type == VK_INDEX_TYPE_UINT8_EXT && !device.IsExtIndexTypeUint8Supported()) {
        vk_index_type = VK_INDEX_TYPE_UINT16;
        if (uint8_pass) {
            const BufferArena::ImmediateScope immediate{arena};
            std::tie(vk_buffer, vk_offset) = uint8_pass->Assemble(num_indices, buffer, offset);
        } else if (device.GetDriverID() == VK_DRIVER_ID_QUALCOMM_PROPRIETARY) {
            ReserveNullBuffer();
            vk_buffer = *null_buffer;
            vk_offset = 0;
        }
    }
    if (vk_buffer == VK_NULL_HANDLE) {
        ReserveNullBuffer();
        vk_buffer = *null_buffer;
    }
    arena.BindIndex(vk_buffer, vk_offset, vk_index_type,
                    VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::IndexRebind));
}

void BufferCacheRuntime::BindQuadIndexBuffer(PrimitiveTopology topology, u32 first, u32 count,
                                           bool provoke_last) {
    if (count < 4) {
        ReserveNullBuffer();
        arena.BindIndex(*null_buffer, 0, VK_INDEX_TYPE_UINT32, false);
        return;
    }

    const auto& indices = topology == PrimitiveTopology::Quads
                              ? quad_array_index_buffers[provoke_last]
                              : quad_strip_index_buffers[provoke_last];
    indices->UpdateBuffer(first + count);
    indices->BindBuffer(first);
}

bool BufferCacheRuntime::HasQuadIndexCapacity(PrimitiveTopology topology, u32 required_indices,
                                              bool provoke_last) const noexcept {
    if (topology == PrimitiveTopology::Quads) {
        return quad_array_index_buffers[provoke_last] &&
               quad_array_index_buffers[provoke_last]->HasCapacity(required_indices);
    }
    if (topology == PrimitiveTopology::QuadStrip) {
        return quad_strip_index_buffers[provoke_last] &&
               quad_strip_index_buffers[provoke_last]->HasCapacity(required_indices);
    }
    return false;
}

void BufferCacheRuntime::BindGeneratedIndexBuffer(const StagingBufferRef& indices) {
    arena.BindIndex(indices.buffer, indices.offset, VK_INDEX_TYPE_UINT32, false);
}

void BufferCacheRuntime::BindVertexBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size, u32 stride) {
    if (index >= device.GetMaxVertexInputBindings()) {
        return;
    }
    if (buffer != VK_NULL_HANDLE && size != 0 && IsVertexRepacked(index)) {
        const BufferArena::ImmediateScope immediate{arena};
        const auto repacked =
            vertex_repack_pass->Assemble(buffer, offset, size, u64{offset} + size);
        if (!repacked) {
            return;
        }
        buffer = repacked->first;
        offset = static_cast<u32>(repacked->second);
        size = static_cast<u32>((u64{size} + 68) / 69 * 72);
        stride = 72;
    }
    if (device.IsExtExtendedDynamicStateSupported()) {
        arena.BindVertex(index, buffer, offset, size, stride, true);
        return;
    }
    if (!device.HasNullDescriptor() && buffer == VK_NULL_HANDLE) {
        ReserveNullBuffer();
        buffer = *null_buffer;
        offset = 0;
    }
    arena.BindVertex(index, buffer, offset, 0, 0, false);
}

void BufferCacheRuntime::BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    boost::container::static_vector<VkBuffer, VideoCommon::NUM_VERTEX_BUFFERS> buffer_handles(bindings.buffers.size());
    for (u32 i = 0; i < bindings.buffers.size(); ++i) {
        auto handle = bindings.buffers[i]->Handle();
        if (handle == VK_NULL_HANDLE) {
            bindings.offsets[i] = 0;
            bindings.sizes[i] = VK_WHOLE_SIZE;
            if (!device.HasNullDescriptor()) {
                ReserveNullBuffer();
                handle = *null_buffer;
            }
        }
        buffer_handles[i] = handle;
        const u32 binding = bindings.min_index + i;
        if (handle != VK_NULL_HANDLE && IsVertexRepacked(binding) && bindings.strides[i] == 69 &&
            bindings.sizes[i] > 0) {
            const BufferArena::ImmediateScope immediate{arena};
            const auto repacked = vertex_repack_pass->Assemble(
                handle, static_cast<u32>(bindings.offsets[i]), static_cast<u32>(bindings.sizes[i]),
                bindings.buffers[i]->SizeBytes());
            if (!repacked) {
                continue;
            }
            buffer_handles[i] = repacked->first;
            bindings.offsets[i] = repacked->second;
            bindings.sizes[i] = (bindings.sizes[i] + 68) / 69 * 72;
            bindings.strides[i] = 72;
            static bool reported = false;
            if (!reported) {
                LOG_INFO(Render_Vulkan, "GPU vertex repacking active: 69 -> 72 bytes");
                reported = true;
            }
        }
    }
    const u32 device_max = device.GetMaxVertexInputBindings();
    const u32 min_binding = (std::min)(bindings.min_index, device_max);
    const u32 max_binding = (std::min)(bindings.max_index, device_max);
    const u32 binding_count = max_binding - min_binding;
    if (binding_count == 0) {
        return;
    }
    const std::span<const VkBuffer> handles{buffer_handles.data(), binding_count};
    const std::span<const u64> offsets{bindings.offsets.data(), binding_count};
    const std::span<const u64> sizes{bindings.sizes.data(), binding_count};
    const std::span<const u64> strides{bindings.strides.data(), binding_count};
    arena.BindVertices(min_binding, handles, offsets, sizes, strides,
                       device.IsExtExtendedDynamicStateSupported());
}

void BufferCacheRuntime::BindTransformFeedbackBuffer(u32 index, VkBuffer buffer, u32 offset,
                                                     u32 size) {
    if (!device.IsExtTransformFeedbackSupported()) {
        return;
    }
    if (buffer == VK_NULL_HANDLE) {
        ReserveNullBuffer();
        buffer = *null_buffer;
        offset = 0;
        size = 0;
    }
    const u64 vk_offset = offset;
    const u64 vk_size = size;
    arena.BindTransformFeedback(index, {&buffer, 1}, {&vk_offset, 1}, {&vk_size, 1});
}

void BufferCacheRuntime::BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    if (!device.IsExtTransformFeedbackSupported()) {
        return;
    }
    boost::container::static_vector<VkBuffer, VideoCommon::NUM_VERTEX_BUFFERS> buffer_handles(bindings.buffers.size());
    for (u32 i = 0; i < bindings.buffers.size(); ++i) {
        auto handle = bindings.buffers[i]->Handle();
        if (handle == VK_NULL_HANDLE) {
            ReserveNullBuffer();
            handle = *null_buffer;
            bindings.offsets[i] = 0;
            bindings.sizes[i] = 0;
        }
        buffer_handles[i] = handle;
    }
    arena.BindTransformFeedback(0, buffer_handles, bindings.offsets, bindings.sizes);
}

void BufferCacheRuntime::ReserveNullBuffer() {
    if (!null_buffer) {
        null_buffer = CreateNullBuffer();
    }
}

vk::Buffer BufferCacheRuntime::CreateNullBuffer() {
    VkBufferCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = 4,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        create_info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        create_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    vk::Buffer ret = memory_allocator.CreateBuffer(create_info, MemoryUsage::DeviceLocal);
    if (device.HasDebuggingToolAttached()) {
        ret.SetObjectNameEXT("Null buffer");
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([buffer = *ret](vk::CommandBuffer cmdbuf) {
        cmdbuf.FillBuffer(buffer, 0, VK_WHOLE_SIZE, 0);
    });

    return ret;
}

}
