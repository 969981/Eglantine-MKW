// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>
#include <queue>

#include "common/common_types.h"
#include "common/core_pinning.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/switches.h"
#include "common/thread.h"
#include "video_core/delayed_destruction_ring.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_profile.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

class FenceBase {
public:
    explicit FenceBase(bool is_stubbed_) : is_stubbed{is_stubbed_} {}

    bool IsStubbed() const {
        return is_stubbed;
    }

protected:
    bool is_stubbed;
};

template <typename Traits>
class FenceManager {
    using TFence = typename Traits::FenceType;
    using TTextureCache = typename Traits::TextureCacheType;
    using TBufferCache = typename Traits::BufferCacheType;
    using TQueryCache = typename Traits::QueryCacheType;
    static constexpr bool can_async_check = Traits::HAS_ASYNC_CHECK;

public:
    void TickFrame() {
        std::unique_lock lock(ring_guard);
        delayed_destruction_ring.Tick();
    }

    void SignalOrdering() {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.AccumulateFlushes();
    }

    void SignalReference() {
        std::function<void()> do_nothing([] {});
        SignalFence(std::move(do_nothing));
    }

    static std::function<void()> TrackFencedOperation(std::function<void()>&& func) {
        Tegra::g_nx2_async_reports_pending.fetch_add(1, std::memory_order_release);
        return [operation = std::move(func)]() mutable {
            operation();
            Tegra::g_nx2_async_reports_pending.fetch_sub(1, std::memory_order_release);
        };
    }

    void SyncOperation(std::function<void()>&& func) {
        std::scoped_lock lock{uncommitted_guard};
        uncommitted_operations.emplace_back(TrackFencedOperation(std::move(func)));
        HoldUncommitted();
    }

    void SignalFence(std::function<void()>&& func, bool force_completion = false) {
        Nx2Profile::Scope profile_scope{Nx2Profile::Zone::Fence};
        const bool delay_fence = force_completion || (Settings::IsGPUFenceBehaviorDefault() ? Settings::IsGPULevelHigh() : Settings::IsGPUFenceBehaviorBalanced() || Settings::IsGPUFenceBehaviorAccurate());
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        auto [should_flush, committed_flushes] = CommitCacheFlushes();
        if (!delay_fence && committed_flushes == 0 && SkipEmptyFence()) {
            Nx2Profile::Scope skipped_scope{Nx2Profile::Zone::FenceSkipped};
            func();
            rasterizer.InvalidateGPUCache();
            return;
        }
        skipped_fences = 0;
        should_flush |= force_completion || query_cache.HasUncommittedFlushes();
        query_cache.CommitAsyncFlushes();
        if constexpr (can_async_check) {
            if (delay_fence && !should_flush && committed_flushes == 0) {
                OperationList inline_ops;
                VideoCommon::GpuSplit::FencedHold inline_hold;
                bool inline_ok = false;
                {
                    std::scoped_lock lock{guard};
                    if (fences.empty() && fence_thread_waiting) {
                        std::scoped_lock ulock{uncommitted_guard};
                        inline_ops = std::move(uncommitted_operations);
                        inline_hold = std::move(uncommitted_hold);
                        if (!operation_lists.empty()) {
                            uncommitted_operations = std::move(operation_lists.back());
                            operation_lists.pop_back();
                        } else {
                            uncommitted_operations = OperationList{};
                            uncommitted_operations.reserve(64);
                        }
                        inline_ok = true;
                    }
                }
                if (inline_ok) {
                    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
                    query_cache.PopAsyncFlushes();
                    for (auto& operation : inline_ops) {
                        operation();
                    }
                    func();
                    inline_hold.Release();
                    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
                    if (inline_ops.capacity() != 0) {
                        inline_ops.clear();
                        std::scoped_lock ulock{uncommitted_guard};
                        RecycleOperations(std::move(inline_ops));
                    }
                    rasterizer.InvalidateGPUCache();
                    return;
                }
            }
        }
        TFence new_fence = CreateFence(!should_flush);
        if constexpr (can_async_check) {
            guard.lock();
        }
        {
            std::scoped_lock lock{uncommitted_guard};
            if (delay_fence) {
                uncommitted_operations.emplace_back(TrackFencedOperation(std::move(func)));
                HoldUncommitted();
            }
            pending_operations.emplace_back(std::move(uncommitted_operations));
            pending_holds.emplace_back(std::move(uncommitted_hold));
            uncommitted_operations.clear();
            if (ReuseOperationLists() && !operation_lists.empty()) {
                uncommitted_operations = std::move(operation_lists.back());
                operation_lists.pop_back();
            } else {
                uncommitted_operations.reserve(64);
            }
        }
        pending_flushes.push_back(committed_flushes);
        QueueFence(new_fence);
        if (!delay_fence) {
            func();
        }
        fences.push(std::move(new_fence));
        if (should_flush) {
            rasterizer.FlushCommands();
        }
        if constexpr (can_async_check) {
            const bool wake = fence_thread_waiting;
            guard.unlock();
            if (wake) {
                cv.notify_one();
            }
        }
        rasterizer.InvalidateGPUCache();
    }

    void SignalSyncPoint(u32 value) {
        if (value >= Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS) {
            LOG_ERROR(HW_GPU, "Signal of syncpoint {} past the table, ignored", value);
            return;
        }
        syncpoint_manager.IncrementGuest(value);
        std::function<void()> func([this, value] { syncpoint_manager.IncrementHost(value); });
        SignalFence(std::move(func));
    }

    void KickPendingFences() {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
            return;
        }
        bool has_uncommitted = false;
        {
            std::scoped_lock lock{uncommitted_guard};
            has_uncommitted = !uncommitted_operations.empty();
        }
        bool has_flushes = query_cache.HasUncommittedFlushes();
        if (!has_flushes) {
            std::scoped_lock lock{texture_cache.mutex};
            has_flushes = texture_cache.HasUncommittedFlushes() ||
                          texture_cache.HasAsyncFlushWork();
        }
        if (!has_flushes) {
            std::scoped_lock lock{buffer_cache.mutex};
            has_flushes = buffer_cache.HasUncommittedFlushes();
        }
        if (has_uncommitted || has_flushes) {
            SignalFence([] {});
        }
        SubmitDeferred();
        bool wake = false;
        {
            std::scoped_lock lock{guard};
            wake = !fences.empty() && fence_thread_waiting;
        }
        if (wake) {
            cv.notify_one();
        }
    }

    void WaitPendingFences([[maybe_unused]] bool force) {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<true>();
        } else {
            if (!force) {
                return;
            }
            std::mutex wait_mutex;
            std::condition_variable wait_cv;
            std::atomic<bool> wait_finished{};
            std::function<void()> func([&] {
                std::scoped_lock lk(wait_mutex);
                wait_finished.store(true, std::memory_order_relaxed);
                wait_cv.notify_all();
            });
            SignalFence(std::move(func));
            SubmitDeferred();
            std::unique_lock lk(wait_mutex);
            wait_cv.wait(
                lk, [&wait_finished] { return wait_finished.load(std::memory_order_relaxed); });
        }
    }

    void WaitAllFences(std::stop_token stop) {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<true>();
        } else {
            struct Wait {
                std::mutex mutex;
                std::condition_variable_any cv;
                bool finished = false;
            };
            const auto wait = std::make_shared<Wait>();
            std::function<void()> func([wait] {
                std::scoped_lock lk(wait->mutex);
                wait->finished = true;
                wait->cv.notify_all();
            });
            SignalFence(std::move(func), true);
            SubmitDeferred();
            std::unique_lock lk(wait->mutex);
            wait->cv.wait(lk, stop, [&wait] { return wait->finished; });
        }
    }

protected:
    explicit FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                          TTextureCache& texture_cache_, TBufferCache& buffer_cache_,
                          TQueryCache& query_cache_)
        : rasterizer{rasterizer_}, gpu{gpu_}, syncpoint_manager{gpu.Host1x().GetSyncpointManager()},
          texture_cache{texture_cache_}, buffer_cache{buffer_cache_}, query_cache{query_cache_} {
        if constexpr (can_async_check) {
            fence_thread =
                std::jthread([this](std::stop_token token) { ReleaseThreadFunc(token); });
        }
    }

    virtual ~FenceManager() {
        if constexpr (can_async_check) {
            fence_thread.request_stop();
            cv.notify_all();
            fence_thread.join();
        }
    }

    virtual TFence CreateFence(bool is_stubbed) = 0;
    virtual void QueueFence(TFence& fence) = 0;
    virtual bool IsFenceSignaled(TFence& fence) const = 0;
    virtual void WaitFence(TFence& fence) = 0;
    virtual void SubmitDeferred() {}

    VideoCore::RasterizerInterface& rasterizer;
    Tegra::GPU& gpu;
    Tegra::Host1x::SyncpointManager& syncpoint_manager;
    TTextureCache& texture_cache;
    TBufferCache& buffer_cache;
    TQueryCache& query_cache;

private:
    template <bool force_wait>
    void TryReleasePendingFences() {
        while (!fences.empty()) {
            TFence& current_fence = fences.front();
            if (ShouldWait() && !IsFenceSignaled(current_fence)) {
                if constexpr (force_wait) {
                    WaitFence(current_fence);
                } else {
                    return;
                }
            }
            VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            PopAsyncFlushes(pending_flushes.front());
            pending_flushes.pop_front();
            auto operations = std::move(pending_operations.front());
            pending_operations.pop_front();
            auto hold = std::move(pending_holds.front());
            pending_holds.pop_front();
            for (auto& operation : operations) {
                operation();
            }
            hold.Release();
            if (ReuseOperationLists()) {
                operations.clear();
                RecycleOperations(std::move(operations));
            }
            {
                std::unique_lock lock(ring_guard);
                delayed_destruction_ring.Push(std::move(current_fence));
            }
            fences.pop();
        }
    }

    void ReleaseThreadFunc(std::stop_token stop_token) {
        Common::SetCurrentThreadName("GPUFencingThread");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        Common::SetCurrentThreadToPerformanceCores();
        Common::PinCurrentThread(Common::PinnedRole::GpuWorker);

        static const size_t MaxBatch = [] {
            const char* value = Common::Switch::Get("EDEN_NX2_FENCE_BATCH");
            return value != nullptr && value[0] == '0' ? size_t{1} : size_t{64};
        }();
        struct Released {
            TFence fence;
            OperationList operations;
            VideoCommon::GpuSplit::FencedHold hold;
            u8 flushes;
        };
        std::vector<Released> batch;
        batch.reserve(MaxBatch);
        const auto take_front = [&] {
            batch.push_back({std::move(fences.front()), std::move(pending_operations.front()),
                             std::move(pending_holds.front()), pending_flushes.front()});
            fences.pop();
            pending_operations.pop_front();
            pending_holds.pop_front();
            pending_flushes.pop_front();
        };
        while (!stop_token.stop_requested()) {
            {
                std::unique_lock lock(guard);
                cv.wait(lock, [&] {
                    fence_thread_waiting = !stop_token.stop_requested() && fences.empty();
                    return !fence_thread_waiting;
                });
                fence_thread_waiting = false;
                if (stop_token.stop_requested()) [[unlikely]] {
                    return;
                }
                take_front();
            }
            if (!batch.front().fence->IsStubbed()) {
                WaitFence(batch.front().fence);
            }
            {
                std::unique_lock lock(guard);
                while (batch.size() < MaxBatch && !fences.empty() &&
                       (fences.front()->IsStubbed() || IsFenceSignaled(fences.front()))) {
                    take_front();
                }
            }
            if (!batch.empty()) {
                VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            }
            size_t texture_pops = 0;
            size_t buffer_pops = 0;
            for (const Released& released : batch) {
                texture_pops += (released.flushes & TextureFlushes) != 0 ? 1 : 0;
                buffer_pops += (released.flushes & BufferFlushes) != 0 ? 1 : 0;
            }
            if (texture_pops != 0) {
                std::scoped_lock lock{texture_cache.mutex};
                for (size_t i = 0; i < texture_pops; ++i) {
                    texture_cache.PopAsyncFlushes();
                }
            }
            if (buffer_pops != 0) {
                std::scoped_lock lock{buffer_cache.mutex};
                const u64 start = Nx2Profile::Enabled() ? Nx2Profile::Now() : 0;
                for (size_t i = 0; i < buffer_pops; ++i) {
                    buffer_cache.PopAsyncFlushes();
                }
                if (Nx2Profile::Enabled()) {
                    Nx2Profile::g_fencing_lock_ns.fetch_add(Nx2Profile::Now() - start,
                                                            std::memory_order_relaxed);
                    Nx2Profile::g_fencing_pops.fetch_add(buffer_pops, std::memory_order_relaxed);
                }
            }
            for (Released& released : batch) {
                query_cache.PopAsyncFlushes();
                for (auto& operation : released.operations) {
                    operation();
                }
                released.hold.Release();
                if (ReuseOperationLists()) {
                    released.operations.clear();
                }
            }
            if (!batch.empty()) {
                VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            }
            if (ReuseOperationLists()) {
                std::scoped_lock lock{uncommitted_guard};
                for (Released& released : batch) {
                    RecycleOperations(std::move(released.operations));
                }
            }
            {
                std::unique_lock lock(ring_guard);
                for (Released& released : batch) {
                    delayed_destruction_ring.Push(std::move(released.fence));
                }
            }
            batch.clear();
        }
    }

    bool ShouldWait() const {
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        return texture_cache.ShouldWaitAsyncFlushes() || buffer_cache.ShouldWaitAsyncFlushes() ||
               query_cache.ShouldWaitAsyncFlushes();
    }

    static constexpr u8 TextureFlushes = 1;
    static constexpr u8 BufferFlushes = 2;

    void PopAsyncFlushes(u8 committed) {
        if (committed & TextureFlushes) {
            std::scoped_lock lock{texture_cache.mutex};
            texture_cache.PopAsyncFlushes();
        }
        if (committed & BufferFlushes) {
            std::scoped_lock lock{buffer_cache.mutex};
            buffer_cache.PopAsyncFlushes();
        }
        query_cache.PopAsyncFlushes();
    }

    struct CacheFlushes {
        bool should_flush;
        u8 committed;
    };

    CacheFlushes CommitCacheFlushes() {
        static constexpr bool prune_empty = true;
        CacheFlushes flushes{};
        {
            std::scoped_lock lock{texture_cache.mutex};
            flushes.should_flush = texture_cache.HasUncommittedFlushes();
            if (texture_cache.HasAsyncFlushWork()) {
                texture_cache.CommitAsyncFlushes();
                flushes.committed |= TextureFlushes;
            }
        }
        {
            std::scoped_lock lock{buffer_cache.mutex};
            if (buffer_cache.HasUncommittedFlushes()) {
                bool committed = true;
                if (prune_empty) {
                    committed = buffer_cache.CommitAsyncFlushesIfNeeded();
                } else {
                    buffer_cache.CommitAsyncFlushes();
                }
                if (committed) {
                    flushes.should_flush = true;
                    flushes.committed |= BufferFlushes;
                }
            }
        }
        return flushes;
    }

    bool SkipEmptyFence() {
        if constexpr (requires { query_cache.HasPendingFenceWork(); }) {
            if (skipped_fences >= 64 || query_cache.HasPendingFenceWork()) {
                return false;
            }
            {
                std::scoped_lock lock{uncommitted_guard};
                if (!uncommitted_operations.empty()) {
                    return false;
                }
            }
            ++skipped_fences;
            return true;
        } else {
            return false;
        }
    }

    void HoldUncommitted() {
        VideoCommon::GpuSplit::Get().TrackFencedWrite(uncommitted_hold);
    }

    static bool ReuseOperationLists() {
        static constexpr bool enabled = true;
        return enabled;
    }

    void RecycleOperations(std::vector<std::function<void()>>&& operations) {
        if (operation_lists.size() < 64 && operations.capacity() != 0) {
            operation_lists.emplace_back(std::move(operations));
        }
    }

    std::queue<TFence> fences;
    using OperationList = std::vector<std::function<void()>>;
    OperationList uncommitted_operations;
    std::vector<OperationList> operation_lists;
    std::deque<OperationList> pending_operations;
    VideoCommon::GpuSplit::FencedHold uncommitted_hold;
    std::deque<VideoCommon::GpuSplit::FencedHold> pending_holds;
    std::deque<u8> pending_flushes;
    u32 skipped_fences{};

    std::mutex guard;
    std::mutex ring_guard;
    std::mutex uncommitted_guard;
    std::condition_variable cv;
    bool fence_thread_waiting{};

    std::jthread fence_thread;

    DelayedDestructionRing<TFence, 8> delayed_destruction_ring;
};

}
