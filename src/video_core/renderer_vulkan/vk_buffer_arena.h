// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <optional>
#include <source_location>
#include <span>

#include "common/common_types.h"
#include "video_core/buffer_cache/command_arena.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/vertex_bind_tracker.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

class BufferArena {
public:
    enum class Barrier : u8 { PreCopy, PostCopy, HostRead };
    enum class CopyMode : u8 { Plain, Batched, UploadBuffer, ListSlots, ValueSync };

    explicit BufferArena(const Device& device, Scheduler& scheduler);
    ~BufferArena();

    BufferArena(const BufferArena&) = delete;
    BufferArena& operator=(const BufferArena&) = delete;

    void OutsideRenderPass(std::source_location location = std::source_location::current());
    void Copy(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies, CopyMode mode,
              bool barrier);
    void CopyBarrier(Barrier barrier);
    void Clear(VkBuffer buffer, u32 offset, size_t size, u32 value);
    void Fill(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkAccessFlags dst_access);
    void IndexTable(VkBuffer src, VkDeviceSize src_offset, VkBuffer dst, VkDeviceSize size);
    void BindIndex(VkBuffer buffer, VkDeviceSize offset, VkIndexType type, bool tracked);
    void BindRestartIndex(VkBuffer buffer, VkDeviceSize offset, VkIndexType type, u32 marker);
    void BindVertex(u32 index, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                    VkDeviceSize stride, bool extended);
    void BindVertices(u32 first, std::span<const VkBuffer> buffers, std::span<const u64> offsets,
                      std::span<const u64> sizes, std::span<const u64> strides, bool extended);
    void BindTransformFeedback(u32 first, std::span<const VkBuffer> buffers,
                               std::span<const u64> offsets, std::span<const u64> sizes);

    struct VertexReads {
        u64 pipeline;
        u64 vertex;
        u64 fragment;
        u32 reads;
        u32 enabled;
        u32 disabled;
    };
    [[nodiscard]] static bool ChecksVertexReads() noexcept;
    void CheckVertexReads(const VertexReads& reads);

    [[nodiscard]] u64 Now() const noexcept {
        if (enabled) [[likely]] {
            return clock.Now();
        }
        return NowSlow();
    }
    [[nodiscard]] bool IsFree(u64 stamp) const noexcept;
    [[nodiscard]] u64 MappedFast(u64 now) const noexcept {
        if (enabled && (now >> 6) == back_clock_stamp) [[likely]] {
            return back_mapped_cache;
        }
        return ~u64{0};
    }
    [[nodiscard]] u64 GpuTickFast() const noexcept {
        return back_gpu_tick_cache;
    }
    [[nodiscard]] bool IsFreeFast(u64 stamp, u64 now) const noexcept {
        if (enabled && (now >> 6) == back_clock_stamp) [[likely]] {
            if (stamp > back_mapped_cache) [[likely]] {
                return false;
            }
            return clock.TickAt(stamp, back_mapped_cache) <= back_gpu_tick_cache;
        }
        return IsFreeFastSlow(stamp, now);
    }
    [[nodiscard]] std::optional<u64> TickOf(u64 stamp) const noexcept;
    [[nodiscard]] const VideoCommon::ArenaClock* Clock() const noexcept {
        return enabled ? &clock : nullptr;
    }

    void WaitForWrite(u64 stamp);
    void PlayWriteWait(u64 stamp);

    void Play();

    struct Collect {
        explicit Collect(VideoCommon::CommandArena& into) noexcept {
            collecting = &into;
            collect_stamp = 0;
        }
        ~Collect() {
            collecting = nullptr;
        }
    };
    [[nodiscard]] static bool Collecting() noexcept {
        return collecting != nullptr;
    }
    [[nodiscard]] u64 CloseCollected() noexcept {
        const u64 stamp = clock.Close();
        moved_collects += collect_stamp != 0 && collect_stamp != stamp ? 1 : 0;
        collect_stamp = 0;
        return stamp;
    }
    void PlayCollected(const VideoCommon::CommandArena& commands, u64 stamp);
    void MapCollected(u64 stamp);
    void PlayDrawCommands(const VideoCommon::CommandArena& commands, u32 ensure_vertex_mask);
    void BindDrawBuffersAgain(const VideoCommon::CommandArena& commands, u32 ensure_vertex_mask);
    void RebindVerticesIfNewCommandBuffer(u32 enabled_mask);
    void TickFrame();

    static void PlayPending() {
        if (BufferArena* const arena = pending) [[unlikely]] {
            arena->Play();
        }
    }

    static void CheckRecord(const char* where, std::source_location location);

    struct SideScope {
        SideScope() noexcept
            : tracking{checks_records.load(std::memory_order_relaxed) &&
                       VideoCommon::GpuSplit::check_owner} {
            if (tracking) {
                ++side_depth;
            }
        }
        ~SideScope() {
            if (tracking) {
                --side_depth;
            }
        }

    private:
        const bool tracking;
    };

    struct ImmediateScope {
        explicit ImmediateScope(BufferArena& arena_) noexcept;
        ~ImmediateScope() {
            if (enabled) {
                --immediate_depth;
            }
        }

    private:
        const bool enabled;
    };

private:
    enum class Op : u16 {
        OutsideRenderPass,
        Copy,
        CopyBarrier,
        Clear,
        Fill,
        IndexTable,
        BindIndex,
        BindRestartIndex,
        BindVertex,
        BindVertices,
        BindTransformFeedback,
        CheckVertexReads,
    };
    struct OutsideBody {};
    struct CopyBody {
        VkBuffer src;
        VkBuffer dst;
        CopyMode mode;
        bool barrier;
    };
    struct BarrierBody {
        Barrier barrier;
    };
    struct ClearBody {
        VkBuffer buffer;
        u64 size;
        u32 offset;
        u32 value;
    };
    struct FillBody {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkDeviceSize size;
        VkAccessFlags dst_access;
    };
    struct IndexTableBody {
        VkBuffer src;
        VkBuffer dst;
        VkDeviceSize src_offset;
        VkDeviceSize size;
    };
    struct BindIndexBody {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkIndexType type;
        bool tracked;
    };
    struct BindRestartIndexBody {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkIndexType type;
        u32 marker;
    };
    struct BindVertexBody {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkDeviceSize size;
        VkDeviceSize stride;
        u32 index;
        bool extended;
    };
    struct VertexBinding {
        VkBuffer buffer;
        VkDeviceSize offset;
        VkDeviceSize size;
        VkDeviceSize stride;
    };
    struct BindVerticesBody {
        u32 first;
        bool extended;
    };
    struct BindFeedbackBody {
        u32 first;
    };

    template <typename Body, typename E = u8>
    void Submit(Op op, const Body& body, std::span<const E> array = {});

    void Exec(const OutsideBody& body, std::span<const u8>);
    void Exec(const CopyBody& body, std::span<const VkBufferCopy> copies);
    void Exec(const BarrierBody& body, std::span<const u8>);
    void Exec(const ClearBody& body, std::span<const u8>);
    void Exec(const FillBody& body, std::span<const u8>);
    void Exec(const IndexTableBody& body, std::span<const u8>);
    void Exec(const BindIndexBody& body, std::span<const u8>);
    void Exec(const BindRestartIndexBody& body, std::span<const u8>);
    void Exec(const BindVertexBody& body, std::span<const u8>);
    void Exec(const BindVerticesBody& body, std::span<const VertexBinding> bindings);
    void Exec(const BindFeedbackBody& body, std::span<const VertexBinding> bindings);
    void Exec(const VertexReads& body, std::span<const u8>);
    void NoteVerticesBound(u32 first, size_t count);

    void PlayRecords(const VideoCommon::CommandArena& commands,
                     std::optional<VertexReads>* deferred_vertex_reads = nullptr);

    static inline thread_local BufferArena* pending{};
    static inline thread_local VideoCommon::CommandArena* collecting{};
    static inline thread_local u64 collect_stamp{};
    static inline thread_local u32 side_depth{};
    static inline thread_local u32 immediate_depth{};
    static inline std::atomic<bool> checks_records{};
    static inline thread_local bool playing{};

    [[nodiscard]] u64 NowSlow() const noexcept;
    [[nodiscard]] bool IsFreeFastSlow(u64 stamp, u64 now) const noexcept;

    const Device& device;
    Scheduler& scheduler;
    const bool enabled;
    const bool pass_strides;
    VideoCommon::CommandArena queued;
    VideoCommon::CommandArena play;
    VideoCommon::ArenaClock clock;
    mutable u64 back_clock_stamp{};
    mutable u64 back_mapped_cache{};
    mutable u64 back_gpu_tick_cache{};

    VkBuffer bound_index_buffer = VK_NULL_HANDLE;
    VkDeviceSize bound_index_offset = 0;
    VkIndexType bound_index_type = VK_INDEX_TYPE_UINT32;
    u64 bound_index_epoch = 0;
    bool bound_index_valid = false;

    struct BoundVertexState {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        VkDeviceSize size = 0;
        VkDeviceSize stride = 0;
        u64 epoch = 0;
        bool extended = false;
        bool valid = false;
    };
    std::array<BoundVertexState, 32> bound_vertices{};
    u64 last_vertex_epoch = 0;
    u32 bound_in_epoch_mask = 0;

    VertexBindTracker vertex_binds;
    u64 vertex_checks{};
    u64 vertex_misses{};
    u64 vertex_unbound{};

    u64 plays{};
    u64 played_records{};
    u64 direct_records{};
    std::atomic<u64> immediates{};
    u64 unowned_stamps{};
    u64 moved_collects{};
    bool unlend_seen{};
    void NoteStamp() noexcept {
        if (VideoCommon::GpuSplit::UnlendEnabled()) {
            unlend_seen = true;
            unowned_stamps += VideoCommon::GpuSplit::PlayingUnlent() ? 1 : 0;
        }
    }
    static inline std::atomic<u64> outside_records{};
};

}
