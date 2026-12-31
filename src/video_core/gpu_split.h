// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/scope_exit.h"
#include "video_core/front_sleep.h"
#include "video_core/nx2_render_follower.h"
#include "video_core/split_write_tracker.h"

namespace Core {
class System;
}

namespace Tegra {
class MemoryManager;
}

namespace Tegra::Engines {
class EngineInterface;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace VideoCommon {

enum class DrainSite : u32 {
    Other,
    FetchDrain,
    Acquire,
    AcquireTrigger,
    AcquirePoll,
    SemaphoreFlush,
    FenceRelease,
    ListWriters,
    ListSync,
    ListFlush,
    MacroDmaRead,
    MacroDmaWrites,
    MacroDmaFlush,
    GpSyncFence,
    Map,
    FrontStart,
    FrontVerify,
    SafeRead,
    Count,
};

inline constexpr std::array<const char*, static_cast<size_t>(DrainSite::Count)> drain_site_names{
    "other",       "fetch drain",     "acquire",    "acquire trigger", "acquire poll",
    "semaphore flush", "fence release",
    "list writers", "list sync",      "list flush", "macro dma read",  "macro dma writes",
    "macro dma flush",
    "gp sync fence", "map",           "front start", "front verify", "safe read",
};

enum class AcquireUnsettled : u32 {
    Elsewhere,
    Unknown,
    Writes,
    Unnoted,
    Fenced,
    Count,
};

enum class QmdLoss : u32 {
    Mappings,
    Unreadable,
    WrittenAfter,
    ReleasedInto,
    TooMany,
    Count,
};

enum class QmdBase : u32 {
    ExactNote,
    ExactMemory,
    LowerBound,
    Unknown,
    Diverted,
    Count,
};

struct AcquireStats {
    std::atomic<u64> qmd_valued{};
    std::atomic<u64> qmd_waits{};
    std::atomic<u64> qmd_late{};
    std::atomic<u64> qmd_unvalued{};
    std::atomic<u64> qmd_takeovers{};
    std::atomic<u64> qmd_inline_reads{};
    std::atomic<u64> qmd_patched_reads{};
    std::array<std::atomic<u64>, static_cast<size_t>(QmdLoss::Count)> qmd_losses{};
    std::array<std::atomic<u64>, static_cast<size_t>(QmdBase::Count)> qmd_reduction_bases{};
};
inline AcquireStats g_acquire_stats;

inline void Count(std::atomic<u64>& counter, u64 amount = 1) {
    counter.fetch_add(amount, std::memory_order_relaxed);
}

class GpuSplit {
public:
    static GpuSplit& Get() {
        return instance;
    }

    [[nodiscard]] bool Active() const {
        return active;
    }
    [[nodiscard]] bool FrontMacros() const {
        return front_macros;
    }

    [[nodiscard]] static bool OnBackThread() {
        return on_back_thread || render_lent;
    }
    [[nodiscard]] static bool OnRenderThread() {
        return on_render_thread;
    }
    [[nodiscard]] static bool LendsToRender() {
        return on_back_thread && instance.render_owns;
    }
    [[nodiscard]] static bool PlayingUnlent() {
        return on_render_thread && !render_lent;
    }
    static void JoinRender(std::source_location site = std::source_location::current()) {
        if (on_back_thread && instance.render_follower) {
            instance.WaitRender(site);
        }
    }
    static void MarkGpuThread() {
        on_gpu_thread = true;
    }
    [[nodiscard]] static bool OwnsScheduler() {
        if (on_render_thread) {
            return true;
        }
        if (on_back_thread && instance.render_owns) {
            return false;
        }
        return Get().BackRunning() ? on_back_thread && !instance.RenderPending() : on_gpu_thread;
    }
    void SetIdleHook(void (*hook)(void*), void* argument) {
        idle_hook = hook;
        idle_argument = argument;
    }
    [[nodiscard]] bool BackRunning() const {
        return back_running.load(std::memory_order_acquire);
    }
    void RequestIdleHook();
    void SettleIdleBack();
    [[nodiscard]] bool FrontWaitsForBack() const {
        return wait_target.load(std::memory_order_relaxed) != ~u64{0} ||
               hook_requested.load(std::memory_order_relaxed) || front_sleep.Waiting();
    }

    void MaybeStart(Core::System& system);
    void Stop();

    void SetRenderFollowerSupported(bool supported) {
        render_follower_supported = supported;
    }
    [[nodiscard]] bool CanPostRender() const {
        return on_back_thread && render_terminal_draw && render_follower.has_value();
    }
    [[nodiscard]] bool CanPostRenderClear() const {
        return on_back_thread && render_terminal_clear && render_unlend_clear &&
               render_follower.has_value();
    }
    [[nodiscard]] static bool UnlendEnabled() {
        return instance.render_unlend || instance.render_unlend_clear;
    }
    [[nodiscard]] static bool Unlends() {
        return on_back_thread && instance.render_unlend;
    }
    [[nodiscard]] static bool UnlendsClear() {
        return on_back_thread && instance.render_unlend_clear;
    }
    [[nodiscard]] static bool UnlendsMesh() {
        return on_back_thread && instance.render_unlend && instance.unlend_mesh;
    }
    [[nodiscard]] static bool SoftReleasesEnabled() noexcept {
        return instance.render_unlend || instance.render_unlend_clear;
    }
    [[nodiscard]] static bool SoftReleasesOnBack() {
        return on_back_thread && SoftReleasesEnabled();
    }
    [[nodiscard]] u64 Starts() const {
        return starts;
    }
    [[nodiscard]] u64 EntryTag(u64 position) const {
        return (starts << 48) | position;
    }
    static void SetPlayingPosition(u64 position) {
        playing_position = position;
    }
    void NoteUnlentClear() {
        ++render_unlent_clears;
    }
    void NoteClearLent() {
        ++render_lent_clears;
    }
    void NoteUnlentDraw() {
        ++render_unlent_draws;
    }
    void NoteLentDraw() {
        ++render_lent_draws;
    }
    template <typename Packet>
    void PostRender(Packet&& packet) {
        const u64 position = back_entry_start;
        render_follower->Post(
            position, [entry = position, body = std::forward<Packet>(packet)]() mutable {
                SetPlayingPosition(entry);
                SCOPE_EXIT {
                    SetPlayingPosition(~u64{0});
                };
                body();
            });
    }
    template <typename Packet>
    void PostRenderOp(Packet&& packet) {
        const u64 position = back_entry_start;
        FencedHold hold = TrackFencedWrite();
        render_follower->Post(
            position,
            [entry = position, held = std::move(hold), body = std::forward<Packet>(packet)]() mutable {
                SetPlayingPosition(entry);
                SCOPE_EXIT {
                    SetPlayingPosition(~u64{0});
                };
                body();
                held.Release();
            });
    }
    class FencedHold {
    public:
        FencedHold() = default;
        FencedHold(FencedHold&& other) noexcept
            : split{std::exchange(other.split, nullptr)}, tag{other.tag} {}
        FencedHold& operator=(FencedHold&& other) noexcept {
            if (this != &other) {
                Release();
                split = std::exchange(other.split, nullptr);
                tag = other.tag;
            }
            return *this;
        }
        FencedHold(const FencedHold&) = delete;
        FencedHold& operator=(const FencedHold&) = delete;
        ~FencedHold() {
            Release();
        }
        explicit operator bool() const {
            return split != nullptr;
        }
        void Release() {
            if (split != nullptr) {
                std::exchange(split, nullptr)->ReleaseFencedWrite(tag);
            }
        }

    private:
        friend class GpuSplit;
        FencedHold(GpuSplit* owner, u64 entry) : split{owner}, tag{entry} {}
        GpuSplit* split{};
        u64 tag{};
    };
    [[nodiscard]] FencedHold TrackFencedWrite();
    void TrackFencedWrite(FencedHold& hold);
    void NoteFencedWrite(DAddr device_address, u64 size);
    template <typename Call>
    void LendRender(Call&& call, std::source_location = std::source_location::current()) {
        if (!on_back_thread || !render_follower) {
            call();
            return;
        }
        ++render_lends;
        using Stored = std::remove_reference_t<Call>;
        Stored* const target = std::addressof(call);
        LendRenderCall(
            [](void* argument) {
                render_lent = true;
                SCOPE_EXIT {
                    render_lent = false;
                };
                (*static_cast<Stored*>(argument))();
            },
            target);
        if (two_positions) {
            RaisePlayed();
        }
    }
    void WaitRender(std::source_location site = std::source_location::current());
    void RaisePlayed();
    bool RaisePlayedAfterConsumed(u64 position);

    using Effect = SplitWriteTracker::Effect;
    using WriteKind = SplitWriteTracker::WriteKind;
    enum class Writes : u8 { Anywhere, Unplaced, Caches, Noted };
    enum class Landing : u8 { AtRun, Fenced };
    static constexpr u64 FastDrawNeutral = u64{1} << 63;
    static constexpr u64 OverlapRender = u64{1} << 62;
    static bool WritePipeEnabled();
    void StateMethodRun(Tegra::Engines::EngineInterface* engine, u32 method, const u32* arguments,
                        u32 count, Effect effect);
    void CbDataWrite(Tegra::Engines::EngineInterface* engine, const Tegra::MemoryManager& memory,
                     u32 slot, GPUVAddr gpu_addr, u32 value, Effect effect);
    [[nodiscard]] bool CbDataAppends(const Tegra::Engines::EngineInterface* engine,
                                     GPUVAddr gpu_addr) const {
        return cb_data_count == 0 ||
               (cb_data_count < MaxCbWords && cb_data_engine == engine &&
                gpu_addr == cb_data_start_addr + u64{cb_data_count} * sizeof(u32));
    }
    [[nodiscard]] bool HasCbData() const {
        return cb_data_count != 0;
    }
    void FlushCbData() {
        if (HasCbData()) [[unlikely]] {
            FlushCbDataSlow();
        }
    }
    static bool AcquireKnownReleaseEnabled();
    static bool PayloadReleaseSynchronous(bool is_fence);
    static constexpr u64 AutoMethodKind = ~u64{0};
    static u64 FrontMethodKind(const Tegra::Engines::EngineInterface *engine, u32 method) {
        return static_cast<u64>(MethodKind(engine, method, false));
    }
    void Method(Tegra::Engines::EngineInterface *engine, u32 method, u32 argument, bool is_last,
                const GPUVAddr *segment, Effect effect = Effect::Unknown,
                u64 kind = AutoMethodKind) {
        FlushCbData();
        SelectEngine(engine);
        const size_t words = segment != nullptr ? 2 : 1;
        u64* const entry = Reserve(words);
        entry[0] = (kind == AutoMethodKind
                        ? static_cast<u64>(MethodKind(engine, method, segment != nullptr))
                        : kind) |
                   (is_last ? IsLast : 0) | (segment != nullptr ? HasSegment : 0) |
                   (u64{method & 0xffff} << 8) | (u64{argument} << 32);
        if (segment != nullptr) {
            entry[1] = *segment;
        }
        Commit(words, effect);
    }
    void MultiMethod(Tegra::Engines::EngineInterface* engine, u32 method, const u32* words,
                     u32 amount, u32 methods_pending, const GPUVAddr* segment,
                     Effect effect = Effect::Unknown);
    void MacroWrite(Tegra::Engines::EngineInterface *engine, u32 method, u32 argument,
                    Effect effect = Effect::Unknown, u64 kind = AutoMethodKind) {
        FlushCbData();
        SelectEngine(engine);
        u64* const entry = Reserve(1);
        entry[0] =
            (kind == AutoMethodKind ? static_cast<u64>(MethodKind(engine, method, false)) : kind) |
            IsLast | Direct | (u64{method & 0xffff} << 8) | (u64{argument} << 32);
        Commit(1, effect);
    }

    void MacroStateWrites(Tegra::Engines::EngineInterface *engine, const u32 *pairs, size_t count,
                          Effect effect, u64 method_kind = AutoMethodKind) {
        if (count == 0) {
            return;
        }
        SelectEngine(engine);
        u64* const entries = Reserve(count);
        const u64 kind = method_kind == AutoMethodKind
                             ? static_cast<u64>(MethodKind(engine, pairs[0], false))
                             : method_kind;
        for (size_t i = 0; i < count; ++i) {
            entries[i] = static_cast<u64>(kind) | IsLast | Direct |
                         (u64{pairs[i * 2] & 0xffff} << 8) | (u64{pairs[i * 2 + 1]} << 32);
        }
        Commit(count, effect);
    }

    void FinishMacro(Tegra::Engines::EngineInterface* engine, Effect effect) {
        FlushCbData();
        SelectEngine(engine);
        u64* const entry = Reserve(1);
        entry[0] = static_cast<u64>(Kind::FinishMacro);
        Commit(1, effect);
    }

    void AddInstances(Tegra::Engines::EngineInterface* engine, u32 count) {
        if (count == 0) {
            return;
        }
        FlushCbData();
        SelectEngine(engine);
        u64* const entry = Reserve(1);
        entry[0] = static_cast<u64>(Kind::AddInstances) | (u64{count} << 32);
        Commit(1, Effect::None);
    }

    bool RepeatableMethod(Tegra::Engines::EngineInterface *engine, u32 method, u32 argument,
                          bool is_last, bool direct, Effect effect, bool verify,
                          bool instance_pairs = false) {
        FlushCbData();
        const u64 word = static_cast<u64>(Kind::Method) |
                         (direct ? IsLast | Direct : (is_last ? IsLast : 0)) |
                         (u64{method & 0xffff} << 8) | (u64{argument} << 32);
        const bool pair = instance_pairs && !verify && method == 0x586 &&
                          repeat_end + 1 == write_position && repeat_end != 0 &&
                          engine == front_engine && published_local < repeat_end &&
                          IsInstanceCountWord(ring[(write_position - 1) & RingMask]);
        const u64 position = write_position - (pair ? 2 : 1);
        const bool repeat = (repeat_end == write_position || pair) && engine == front_engine &&
                            published_local < write_position &&
                            (ring[position & RingMask] & ~(Repeatable | RepeatMask)) == word &&
                            (ring[position & RingMask] & RepeatMask) != RepeatMask;
        if (repeat && !verify) {
            last_entry_start = position;
            ring[position & RingMask] += RepeatOne;
            instance_pair_end = pair ? write_position : ~u64{0};
            writes.Entry(effect, write_position);
            NoteEntryEffect(effect, write_position);
            if (eager_publish && ++eager_repeats >= EagerWords) {
                eager_repeats = 0;
                if (!publish_held && back_idle.load(std::memory_order_relaxed)) {
                    Publish();
                }
            }
            return true;
        }
        SelectEngine(engine);
        u64* const entry = Reserve(1);
        const bool flagged = repeat && write_position == repeat_end;
        entry[0] = word | (flagged ? Repeatable : 0);
        Commit(1, effect);
        repeat_end = write_position;
        return flagged;
    }

    bool RepeatInstanceCount(Tegra::Engines::EngineInterface *engine, u32 argument, bool is_last,
                             bool direct, Effect effect) {
        FlushCbData();
        if (instance_pair_end != write_position || engine != front_engine ||
            published_local >= write_position) {
            return false;
        }
        instance_pair_end = ~u64{0};
        const u64 previous = ring[(write_position - 1) & RingMask];
        const u64 word = (direct ? IsLast | Direct : (is_last ? IsLast : 0)) | (u64{0x5f8} << 8) |
                         (u64{argument} << 32);
        if (!IsInstanceCountWord(previous) || (previous & ~u64{0xf}) != word) {
            return false;
        }
        writes.Entry(effect, write_position);
        return true;
    }

    template <typename Func>
    void Defer(const Func& func, Effect effect = Effect::Unknown, u64 flags = 0) {
        static_assert(std::is_trivially_copyable_v<Func> && alignof(Func) <= alignof(u64));
        FlushCbData();
        constexpr size_t payload = (sizeof(Func) + sizeof(u64) - 1) / sizeof(u64);
        u64* const entry = Reserve(2 + payload);
        entry[0] = static_cast<u64>(Kind::Call) | flags | (u64{payload} << 8);
        entry[1] = reinterpret_cast<u64>(&CallThunk<Func>);
        std::memcpy(entry + 2, &func, sizeof(Func));
        Commit(2 + payload, effect);
    }

    template <typename Func>
    void Defer(const Func& func, u64 flags, Writes writes_kind) {
        Defer(func, Effect::None, flags);
        NoteWrites(writes_kind);
    }
    void DeferFunction(std::function<void()>&& func, Effect effect = Effect::Unknown,
                       u64 flags = FastDrawNeutral);

    template <typename Func>
    void Run(const Func& func, DrainSite site = DrainSite::Other, u64 flags = 0) {
        if (OnBackThread() || !active) {
            func();
            return;
        }
        Defer(func, Effect::Unknown, flags);
        WaitForPending(site);
    }

    static inline bool check_owner{};
    static void CheckOwner(const char* where);

    void Publish();
    class PublishHold {
    public:
        PublishHold(GpuSplit& split_, bool hold) : split{split_}, was_held{split_.publish_held} {
            if (hold) {
                split.publish_held = true;
            }
        }
        ~PublishHold() {
            if (split.publish_held != was_held) {
                split.publish_held = was_held;
                split.PublishIfDue();
            }
        }
        PublishHold(const PublishHold&) = delete;
        PublishHold& operator=(const PublishHold&) = delete;

    private:
        GpuSplit& split;
        bool was_held;
    };
    [[nodiscard]] u64 Position() {
        return write_position;
    }
    [[nodiscard]] u64 Position() const {
        return write_position;
    }
    [[nodiscard]] bool Ran(u64 position) const {
        return FrontPosition(std::memory_order_acquire) >= position;
    }
    void Drain(DrainSite site = DrainSite::Other);
    void WaitForPending(DrainSite site = DrainSite::Other);

    void NoteWriter() {
        FlushCbData();
        last_writer_position = write_position;
        if (eager_publish) {
            Publish();
        }
    }
    bool NotePlacedWriter(DAddr device_begin, u64 size);
    bool NotePlacedWriter(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size);
    bool WaitForWriters();
    void NoteSync() {
        FlushCbData();
        NoteSync(write_position);
    }
    void NoteSync(u64 position) {
        last_sync_position = (std::max)(last_sync_position, position);
    }
    bool WaitForSync();
    bool NoteWrite(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                   WriteKind kind = WriteKind::Other);
    bool NoteSemaphoreRelease(const Tegra::MemoryManager& memory, GPUVAddr address,
                              u64 size = sizeof(u32));
    void NoteWriteAt(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                     u64 position);
    void NoteRelease(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size, u32 value,
                     bool synchronous, bool mirror = false);
    void NoteUnknownWrite() {
        FlushCbData();
        writes.Entry(Effect::Unknown, write_position);
    }
    void NoteCacheWrite();
    void NoteUnplacedWrite();
    void NoteAnyWrite();
    void NoteShimWrite() {
        last_shim_write = write_position;
    }
    void NoteWrites(Writes writes_kind) {
        if (writes_kind == Writes::Anywhere) {
            NoteAnyWrite();
        } else if (writes_kind == Writes::Unplaced) {
            NoteUnplacedWrite();
        } else if (writes_kind == Writes::Caches) {
            NoteCacheWrite();
        }
    }
    [[nodiscard]] u64 LastUnplacedWrite() const {
        return (std::min)(last_unplaced_write, write_position);
    }
    [[nodiscard]] u64 LastMappingChange() const {
        return (std::min)(last_mapping_change, write_position);
    }
    [[nodiscard]] u64 MemoryWritesTarget(const Tegra::MemoryManager& memory, GPUVAddr address,
                                         u64 size) const;
    [[nodiscard]] u64 OtherWritesTarget(const Tegra::MemoryManager& memory,
                                        GPUVAddr address) const;
    bool WaitForWrites(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size);
    static Landing ReportLanding(bool fence_flagged);
    static Landing FenceLanding();
    void NoteSemaphoreWrite(u64 device_address, u32 payload, bool known, bool at_least = false,
                            Landing landing = Landing::AtRun);
    void NoteMirrorSemaphoreWrite(u64 device_address, u32 payload, bool known,
                                  bool fenced = false);
    struct QueuedSemaphoreWrite {
        u32 payload;
        bool known;
        bool at_least;
        bool fenced;
        u64 position;
        u64 entry;
    };
    [[nodiscard]] std::optional<QueuedSemaphoreWrite> QueuedSemaphoreWriteAt(
        u64 device_address) const;
    [[nodiscard]] std::optional<QueuedSemaphoreWrite> QueuedMirrorSemaphoreWriteAt(
        u64 device_address) const;
    void NoteSyncpointIncrement(u32 id, Landing landing = Landing::AtRun);
    [[nodiscard]] bool SyncpointIncrementLanded(u32 id) const;
    void NoteUnknownWrites(u64 device_address, u64 size, Landing landing = Landing::AtRun) {
        for (u64 word = 0; word < size; word += sizeof(u32)) {
            NoteSemaphoreWrite(device_address + word, 0, false, false, landing);
        }
    }
    void NoteUnnotedReleases() {
        unnoted_releases_position = EntryTag(last_entry_start) + 1;
    }
    [[nodiscard]] bool UnnotedReleasesLanded() const;
    void NoteReport(bool fence_flagged) {
        report_without_fence = !fence_flagged;
    }
    [[nodiscard]] bool TakeReportWithoutFence() {
        return std::exchange(report_without_fence, false);
    }
    struct SettledWord {
        u32 value;
        std::optional<u64> release;
    };
    [[nodiscard]] std::optional<SettledWord> SettledWordAt(
        const Tegra::MemoryManager& memory, GPUVAddr address, u64 device_address,
        AcquireUnsettled& why, std::optional<u32>* cache_only_value = nullptr,
        bool* fenced_ran = nullptr, u64* unsettled_target = nullptr,
        std::optional<u32>* current_word = nullptr) const;
    void NoteAcquiredRelease(u64 entry) {
        if (entry >= acquired_release.load(std::memory_order_relaxed)) {
            acquired_release.store(entry + 1, std::memory_order_relaxed);
        }
    }
    [[nodiscard]] bool AcquiredReleasesLanded() const {
        return fenced_landed.load(std::memory_order_acquire) >=
               acquired_release.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool AcquiredReleaseMayLandOn(const Tegra::MemoryManager& memory,
                                                GPUVAddr address, u64 size) const;
    void LandAcquiredReleases(VideoCore::RasterizerInterface& rasterizer);
    void LandAcquiredReleases(VideoCore::RasterizerInterface& rasterizer,
                              const Tegra::MemoryManager& memory, GPUVAddr address, u64 size);
    void NoteConstBufferWrite(const Tegra::MemoryManager& memory, GPUVAddr address,
                              const u32* words, u32 count, u32 stored);
    [[nodiscard]] bool ConstBufferWordsKept(u64 consumed_position) const {
        return cb_words_lost <= consumed_position;
    }
    void OverlayConstBufferWords(u64 consumed_position, u64 begin, u64 size, u8* out) const;
    void DrawEpoch(u64 epoch) {
        writes.DrawEpoch(epoch);
    }
    void NoteDeviceRange(u64 begin, u64 size) {
        if (size != 0) {
            FlushCbData();
            writes.Write(begin, begin + size, write_position, WriteKind::Other);
        }
    }
    u64 SettleWrites();
    u64 RetireWrites();
    void NoteAsyncWrite(u64 begin, u64 size) {
        FlushCbData();
        for (u64 slot = begin >> 4; slot <= (begin + size - 1) >> 4; ++slot) {
            async_writes[AsyncWriteBucket(slot)] = write_position;
        }
        any_async_write = true;
    }
    [[nodiscard]] u64 HasAsyncWrite(u64 begin, u64 size) const {
        u64 newest = 0;
        if (!any_async_write) {
            return newest;
        }
        for (u64 slot = begin >> 4; slot <= (begin + size - 1) >> 4; ++slot) {
            newest = (std::max)(newest, async_writes[AsyncWriteBucket(slot)]);
        }
        return newest;
    }
    void MarkGuestWrite() {
        guest_write_op.store(back_entry_start + 1, std::memory_order_release);
    }
    [[nodiscard]] static bool SiteOnEngine(DrainSite site) noexcept;
    [[nodiscard]] bool UsesEngine(DrainSite site) const {
        return waits_e && SiteOnEngine(site);
    }
    [[nodiscard]] u64 WritePosition() const {
        return write_position;
    }
    [[nodiscard]] u64 ConsumedNow() const {
        return consumed.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool MappingsSettled(u64 consumed_position) const {
        return last_function_position <= consumed_position;
    }
    [[nodiscard]] u64 ReadTarget(u64 begin, u64 end) const {
        return writes.ReadTarget(begin, end);
    }
    [[nodiscard]] const SplitWriteTracker& Writes() const {
        return writes;
    }
    bool WaitUntil(u64 position, DrainSite site) {
        FlushCbData();
        return WaitFor((std::min)(position, write_position), site);
    }
    bool WaitUntilOnEngine(u64 position, DrainSite site) {
        return WaitFor((std::min)(position, write_position), site);
    }

private:
    friend struct GpuSplitTestAccess;

    enum class Kind : u64 {
        Wrap,
        Engine,
        Method,
        Multi,
        Call,
        StateMethod,
        MaxwellMethod,
        StateBlock,
        CbData,
        AddInstances,
        FinishMacro,
    };
    static Kind MethodKind(const Tegra::Engines::EngineInterface* engine, u32 method,
                           bool has_segment);
    static constexpr u64 IsLast = 1 << 4;
    static constexpr u64 HasSegment = 1 << 5;
    static constexpr u64 Direct = 1 << 6;
    static constexpr u64 Repeatable = 1 << 7;
    static constexpr u64 RepeatOne = u64{1} << 24;
    static constexpr u64 RepeatMask = u64{0xff} << 24;
    static_assert(((u64{0xf} | IsLast | HasSegment | Direct) & Repeatable) == 0 &&
                  ((u64{0xffff} << 8) & RepeatMask) == 0);

    static constexpr size_t RingWords = size_t{1} << 20;
    static constexpr size_t RingMask = RingWords - 1;
    static constexpr u32 MaxMultiWords = 8192;
    static constexpr size_t PublishEvery = 256;

    template <typename Func>
    static void CallThunk(const u64* payload) {
        (*reinterpret_cast<const Func*>(payload))();
    }

    u64* Reserve(size_t words) {
        const size_t index = write_position & RingMask;
        if (index + words <= RingWords && write_position + words - consumed_cache <= RingWords)
            [[likely]] {
            return &ring[index];
        }
        return ReserveSlow(words);
    }
    u64* ReserveSlow(size_t words);
    void Commit(size_t words, Effect effect) {
        last_entry_start = write_position;
        write_position += words;
        writes.Entry(effect, write_position);
        NoteEntryEffect(effect, write_position);
        PublishIfDue();
    }
    void NoteEntryEffect(Effect effect, u64 position) {
        if (effect == Effect::Unknown) {
            last_unplaced_write = (std::max)(last_unplaced_write, position);
            last_mapping_change = (std::max)(last_mapping_change, position);
            last_any_write = (std::max)(last_any_write, position);
        } else if (effect == Effect::Gpu || effect == Effect::Draw) {
            last_any_write = (std::max)(last_any_write, position);
        }
    }
    void PublishIfDue() {
        if (publish_held) {
            return;
        }
        const u64 pending = write_position - published_local;
        if (pending >= publish_every ||
            (eager_publish && pending >= EagerWords &&
             back_idle.load(std::memory_order_relaxed))) {
            Publish();
        }
    }
    static bool IsInstanceCountWord(u64 word) {
        const auto kind = static_cast<Kind>(word & 0xf);
        return (kind == Kind::Method || kind == Kind::MaxwellMethod) &&
               ((word >> 8) & 0xffff) == 0x5f8 &&
               (word & (HasSegment | Repeatable | RepeatMask)) == 0;
    }
    static void CheckLayout();
    void WaitForSpace(size_t words);
    void SelectEngine(Tegra::Engines::EngineInterface* engine) {
        if (engine != front_engine) [[unlikely]] {
            SwitchEngine(engine);
        }
    }
    void SwitchEngine(Tegra::Engines::EngineInterface* engine);
    void FlushCbDataSlow();
    bool WaitFor(u64 target, DrainSite site);

    void Backoff(u32 spins, u64 target, bool on_engine = false);
    void SleepForBack(u64 target, bool wait_for_idle = false, bool on_engine = false);
    void RunIdleHook();
    void NotifyBack();
    [[nodiscard]] u64 FrontPosition(std::memory_order order) const {
        return two_positions ? played.load(order) : consumed.load(order);
    }
    [[nodiscard]] bool Reached(u64 target, bool on_engine, std::memory_order order) const {
        return on_engine ? ReachedOnEngine(target, order) : FrontPosition(order) >= target;
    }
    [[nodiscard]] bool ReachedOnEngine(u64 target, std::memory_order order) const;
    void NotifyFront() {
        front_sleep.Notify([this](const FrontSleep::For& wait) {
            const u64 target = wait.target - (std::min)(wait.target, FrontSleep::Lead);
            return Reached(target, wait.on_engine, std::memory_order_seq_cst) &&
                   (!wait.idle || back_quiet.load(std::memory_order_seq_cst));
        });
    }

    void BackLoop(std::stop_token stop_token);
    void RenderLoop();
    [[nodiscard]] bool RenderPending() const {
        return render_follower.has_value() && render_follower->Pending();
    }
    [[nodiscard]] bool CanOverlapRender(u64 entry) const;
    size_t Execute(const u64* entry, size_t words);
    size_t ExecuteImpl(const u64* entry, size_t words);
    void ExecuteRepeated(u64 head);
    void VerifyRepeat(u64 head);

    Core::System* system{};
    bool active{};
    bool eager_publish{};
    static constexpr u64 EagerWords = 16;
    bool verify_repeats{};
    bool front_macros{};
    u32 started_accuracy{};
    u64 starts{};
    std::unique_ptr<u64[]> ring;

    struct SemaphoreWrite {
        u64 position;
        u64 entry;
        u32 payload;
        bool known;
        bool at_least;
        bool fenced;
    };
    [[nodiscard]] bool InMemory(const SemaphoreWrite& write) const {
        return write.position <= FrontPosition(std::memory_order_acquire) &&
               (!write.fenced || fenced_landed.load(std::memory_order_acquire) > write.entry);
    }
    static constexpr size_t NumTrackedSyncpoints = 192;
    std::unordered_map<u64, SemaphoreWrite> semaphore_writes;
    std::unordered_map<u64, SemaphoreWrite> mirror_semaphore_writes;
    size_t semaphore_writes_limit = 1024;
    size_t mirror_semaphore_writes_limit = 1024;
    std::array<SemaphoreWrite, NumTrackedSyncpoints> syncpoint_writes{};
    void NoteSemaphoreWriteTo(std::unordered_map<u64, SemaphoreWrite>& writes_map,
                              size_t& writes_limit, u64 device_address, u32 payload, bool known,
                              bool at_least, Landing landing);

    alignas(128) u64 write_position{};
    u64 last_entry_start{};
    u32 eager_repeats{};
    u64 last_writer_position{};
    u64 last_sync_position{};
    u64 last_function_position{};
    u64 last_unplaced_write{};
    u64 last_mapping_change{};
    u64 last_any_write{};
    u64 last_shim_write{};
    u64 unnoted_releases_position{};
    bool report_without_fence{};
    bool publish_held{};
    std::atomic<u64> acquired_release{};
    struct HeldEntry {
        u64 tag;
        u32 holds;
    };
    std::mutex fenced_mutex;
    std::deque<HeldEntry> fenced_entries;
    u64 fenced_sealed{};
    [[nodiscard]] std::deque<HeldEntry>::iterator FindHeldEntry(u64 tag);
    void ReleaseFencedWrite(u64 tag);
    void SealFencedEntries(u64 position);
    void PublishFencedLanded();
    static constexpr u64 FencedGranuleBits = 4;
    static constexpr u64 FencedPageBits = 12;
    using FencedSlots = std::array<std::atomic<u64>, 4096>;
    alignas(64) FencedSlots fenced_granules{};
    alignas(64) FencedSlots fenced_pages{};
    SplitWriteTracker writes;
    struct ConstBufferWord {
        u64 device;
        u64 position;
        u32 value;
    };
    static constexpr size_t MaxConstBufferWords = 4096;
    std::deque<ConstBufferWord> cb_words;
    u64 cb_words_lost{};
    const Tegra::MemoryManager* note_memory{};
    GPUVAddr note_page{~GPUVAddr{0}};
    u64 note_device{};
    u64 note_function{};
    u64 published_local{};
    u64 consumed_cache{};
    u64 repeat_end{~u64{0}};
    u64 instance_pair_end{~u64{0}};
    size_t publish_every{PublishEvery};
    Tegra::Engines::EngineInterface* front_engine{};
    static constexpr u32 MaxCbWords = 64;
    Tegra::Engines::EngineInterface* cb_data_engine{};
    const Tegra::MemoryManager* cb_data_memory{};
    GPUVAddr cb_data_start_addr{};
    Effect cb_data_effect{Effect::None};
    std::array<u32, MaxCbWords> cb_data_words{};
    std::array<u8, 16> cb_data_slot_last{};
    u32 cb_data_count{};
    u16 cb_data_slot_mask{};

    alignas(128) Tegra::Engines::EngineInterface *back_engine{};
    u64 verify_previous{};
    u64 verify_mergeable{};
    u64 verify_mismatches{};
    u64 verify_report_ns{};

    [[nodiscard]] bool BackQuiet() const {
        return back_quiet.load(std::memory_order_acquire) ||
               !back_running.load(std::memory_order_acquire);
    }

    static GpuSplit instance;
    static inline thread_local bool on_back_thread{};
    static inline thread_local bool on_gpu_thread{};
    alignas(128) void (*idle_hook)(void *){};
    void* idle_argument{};
    alignas(128) std::atomic<bool> hook_requested{};
    alignas(128) std::atomic<bool> back_running{};
    std::atomic<bool> back_quiet{true};

    alignas(128) std::atomic<u64> published{};
    alignas(128) std::atomic<u64> consumed{};
    alignas(128) std::atomic<u64> played{};
    static constexpr size_t AsyncWriteBuckets = size_t{1} << 16;
    [[nodiscard]] static size_t AsyncWriteBucket(u64 slot) {
        return static_cast<size_t>((slot ^ (slot >> 16) ^ (slot >> 32)) & (AsyncWriteBuckets - 1));
    }
    alignas(128) std::vector<u64> async_writes = std::vector<u64>(AsyncWriteBuckets);
    bool any_async_write{};
    alignas(128) std::atomic<u64> fenced_landed{};
    alignas(128) std::atomic<u64> wait_target{~u64{0}};
    alignas(128) std::atomic<bool> back_waiting{};
    std::atomic<bool> back_idle{};
    std::atomic<u32> wake{};
    alignas(128) FrontSleep front_sleep;
    std::jthread back_thread;
    static inline thread_local bool on_render_thread{};
    static inline thread_local bool render_lent{};
    static inline thread_local u64 playing_position{~u64{0}};
    bool render_follower_supported{};
    bool render_terminal_draw{};
    bool render_terminal_clear{};
    bool render_owns{};
    bool render_unlend{};
    bool render_unlend_clear{};
    bool unlend_mesh{true};
    bool fast_draw_restore{};
    bool two_positions{};
    bool waits_e{};
    alignas(128) std::atomic<u64> guest_write_op{};
    u64 back_entry_start{};
    std::optional<Nx2RenderFollower> render_follower;
    std::jthread render_thread;
    u64 render_overlap_entries{};
    u64 render_joins{};
    u64 render_unlent_clears{};
    u64 render_lent_clears{};
    u64 render_unlent_draws{};
    u64 render_lent_draws{};
    struct BlockedEntry {
        u64 head{};
        u64 count{};
    };
    std::array<BlockedEntry, 16> blocked_entries{};
    u32 blocked_entry_count{};
    void NoteBlockedEntry(u64 head);
    void LendRenderCall(void (*call)(void*), void* argument);
    u64 render_lends{};
};

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
inline void GpuSplit::CheckLayout() {
    static_assert(offsetof(GpuSplit, write_position) % 128 == 0);
    static_assert(offsetof(GpuSplit, write_position) >= offsetof(GpuSplit, ring) + sizeof(ring));
    static_assert(offsetof(GpuSplit, back_engine) % 128 == 0);
    static_assert(offsetof(GpuSplit, front_engine) / 128 < offsetof(GpuSplit, back_engine) / 128);
    static_assert(offsetof(GpuSplit, idle_hook) / 128 > offsetof(GpuSplit, verify_report_ns) / 128);
    static_assert(offsetof(GpuSplit, hook_requested) / 128 >
                  offsetof(GpuSplit, idle_argument) / 128);
    static_assert(offsetof(GpuSplit, back_running) / 128 >
                  offsetof(GpuSplit, hook_requested) / 128);
    static_assert(offsetof(GpuSplit, published) % 128 == 0);
    static_assert(offsetof(GpuSplit, consumed) >= offsetof(GpuSplit, published) + 128);
    static_assert(offsetof(GpuSplit, async_writes) >= offsetof(GpuSplit, consumed) + 128);
    static_assert(offsetof(GpuSplit, wait_target) % 128 == 0);
    static_assert(offsetof(GpuSplit, back_waiting) >= offsetof(GpuSplit, wait_target) + 128);
    static_assert(offsetof(GpuSplit, front_sleep) >= offsetof(GpuSplit, back_waiting) + 128);
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

}
