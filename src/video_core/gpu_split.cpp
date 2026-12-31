// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <thread>

#ifdef _MSC_VER
#include <intrin.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <cstring>
#include <limits>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#include <cstdio>
#include <string>

#include "common/core_pinning.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/switches.h"
#include "common/thread.h"
#include "core/core.h"
#include "video_core/engines/engine_interface.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_sampler.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/textures/workers.h"

namespace VideoCommon {

namespace {

void Pause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#else
    std::this_thread::yield();
#endif
}

}

void GpuSplit::CheckOwner(const char* where) {
    if (!instance.BackRunning() || OwnsScheduler()) {
        return;
    }
#ifdef _WIN32
    const DWORD thread = GetCurrentThreadId();
    static std::atomic<u32> reports{};
    if (reports.fetch_add(1) >= 12) {
        return;
    }
    std::string stack;
    void* frames[40];
    const USHORT count = RtlCaptureStackBackTrace(1, 40, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        HMODULE module{};
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(frames[i]), &module)) {
            GetModuleFileNameA(module, name, sizeof(name));
        }
        const char* base_name = std::strrchr(name, '\\');
        stack += fmt::format(" {}+{:#x}", base_name ? base_name + 1 : name,
                             reinterpret_cast<uintptr_t>(frames[i]) -
                                 reinterpret_cast<uintptr_t>(module));
    }
    LOG_ERROR(HW_GPU, "GPU split owner check: {} on thread {} without scheduler ownership; stack:{}",
              where, thread, stack);
#else
    static std::atomic<u32> reports{};
    if (reports.fetch_add(1) >= 12) {
        return;
    }
    std::string stack;
#ifdef __GLIBC__
    void* frames[40];
    const int count = backtrace(frames, 40);
    if (char** const symbols = backtrace_symbols(frames, count)) {
        for (int i = 1; i < count; ++i) {
            stack += fmt::format("\n  {}", symbols[i]);
        }
        std::free(symbols);
    }
#endif
    LOG_ERROR(HW_GPU, "GPU split owner check: {} without scheduler ownership; stack:{}", where,
              stack);
#endif
}

GpuSplit GpuSplit::instance;

bool GpuSplit::WritePipeEnabled() {
    static constexpr bool enabled = true;
    return enabled && !Nx2Perf::Verify();
}

bool GpuSplit::AcquireKnownReleaseEnabled() {
    static constexpr bool enabled = true;
    return enabled;
}

bool GpuSplit::PayloadReleaseSynchronous(bool is_fence) {
    if (!is_fence) {
        return !Settings::IsGPULevelHigh();
    }
    return Settings::IsGPUFenceBehaviorDefault()
               ? !Settings::IsGPULevelHigh()
               : !Settings::IsGPUFenceBehaviorBalanced() && !Settings::IsGPUFenceBehaviorAccurate();
}

void GpuSplit::MaybeStart(Core::System& system_) {
    static const char mode = [] {
        const char* value = Common::Switch::Get("EDEN_NX2_SPLIT");
        return value != nullptr ? value[0] : '2';
    }();
    VideoCommon::Nx2Sampler::Sampler::MaybeStart();
    const bool wanted = mode == '1' || mode == '2';
    if (!wanted || !Tegra::g_nx2_ampere.load(std::memory_order_relaxed)) {
        return;
    }
    const u32 accuracy = static_cast<u32>(Settings::values.current_gpu_accuracy) |
                         static_cast<u32>(Settings::values.dma_accuracy.GetValue()) << 8 |
                         static_cast<u32>(Settings::values.gpu_fence_behavior.GetValue()) << 16;
    if (active) {
        if (accuracy != started_accuracy) {
            Drain();
            started_accuracy = accuracy;
        }
        return;
    }
    if (Settings::values.renderer_backend.GetValue() != Settings::RendererBackend::Vulkan) {
        return;
    }
    started_accuracy = accuracy;
    system = &system_;
    check_owner = Common::Switch::Get("EDEN_NX2_SPLIT_CHECK") != nullptr;
    ring = std::make_unique<u64[]>(RingWords);
    ++starts;
    verify_repeats = Nx2Perf::Verify() && Nx2Perf::On(Nx2Perf::Opt::DrawBeginCoalesce);
    static const bool render_follower_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_FOLLOWER");
        return value != nullptr && value[0] == '1';
    }();
    static const bool render_unlend_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_UNLEND");
        return value != nullptr && value[0] == '1';
    }();
    static const bool render_unlend_clear_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_UNLEND_CLEAR");
        return value == nullptr || value[0] != '0';
    }();
    static const bool render_unlend_mesh_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_UNLEND_MESH");
        return value == nullptr || value[0] != '0';
    }();
    static const bool render_ahead_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_RING");
        return value == nullptr || value[0] != '0';
    }();
    static const bool render_played_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_PLAYED");
        return value == nullptr || value[0] != '0';
    }();
    static const bool render_owns_enabled = [] {
        const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_OWNS");
        return value == nullptr || value[0] != '0';
    }();
    render_owns = false;
    render_unlend = false;
    render_unlend_clear = false;
    unlend_mesh = true;
    if (render_follower_supported && render_follower_enabled) {
        render_terminal_draw = false;
        render_terminal_clear = false;
        render_owns = render_owns_enabled;
        render_unlend = render_unlend_enabled && render_owns;
        render_unlend_clear = render_unlend_clear_enabled && render_owns;
        unlend_mesh = render_unlend_mesh_enabled && render_unlend;
        if (render_unlend) {
            fast_draw_restore = Nx2FastDraw::g_enabled.exchange(false, std::memory_order_relaxed);
        }
        render_overlap_entries = 0;
        render_joins = 0;
        render_unlent_clears = 0;
        render_lent_clears = 0;
        two_positions = render_played_enabled;
        static const bool waits_enabled = [] {
            const char* const value = Common::Switch::Get("EDEN_NX2_RENDER_WAITS_E");
            return value == nullptr || value[0] != '0';
        }();
        waits_e = waits_enabled && two_positions;
        guest_write_op.store(0, std::memory_order_relaxed);
        render_follower.emplace(Nx2RenderFollower::DefaultSpin, render_ahead_enabled);
        render_thread = std::jthread([this] { RenderLoop(); });
        LOG_INFO(HW_GPU, "GPU render follower: enabled{}{}{}{}",
                 render_unlend ? ", unlent draws" : "",
                 render_unlend_clear ? ", unlent clears" : "",
                 render_ahead_enabled ? ", posts ahead" : ", one packet at a time",
                 render_played_enabled ? ", front waits for GPURender" : "");
    }
    back_thread = std::jthread([this](std::stop_token stop_token) { BackLoop(stop_token); });
    active = true;
    eager_publish = Nx2Perf::On(Nx2Perf::Opt::EagerPublish);
#ifdef ARCHITECTURE_x86_64
    const char* jit = Common::Switch::Get("EDEN_NX2_MME_JIT");
    front_macros = mode == '2' && (jit == nullptr || jit[0] != '0');
#endif
    LOG_INFO(HW_GPU, "GPU thread split: engine methods run on a second thread{}",
             front_macros ? ", macros on the first" : "");
}

void GpuSplit::Stop() {
    if (!back_thread.joinable()) {
        return;
    }
    back_thread.request_stop();
    wake.fetch_add(1, std::memory_order_seq_cst);
    wake.notify_one();
    back_thread.join();
    if (render_follower) {
        render_follower->Stop();
        if (render_thread.joinable()) {
            render_thread.join();
        }
        render_follower.reset();
        render_thread = {};
    }
    render_terminal_draw = false;
    render_terminal_clear = false;
    render_owns = false;
    if (render_unlend && fast_draw_restore) {
        Nx2FastDraw::g_enabled.store(true, std::memory_order_relaxed);
    }
    fast_draw_restore = false;
    render_unlend = false;
    render_unlend_clear = false;
    two_positions = false;
    waits_e = false;
    guest_write_op.store(0, std::memory_order_relaxed);
    back_entry_start = 0;
    active = false;
    ring.reset();
    write_position = 0;
    last_writer_position = 0;
    last_sync_position = 0;
    last_function_position = 0;
    last_unplaced_write = 0;
    last_mapping_change = 0;
    last_any_write = 0;
    last_shim_write = 0;
    unnoted_releases_position = 0;
    report_without_fence = false;
    publish_held = false;
    semaphore_writes.clear();
    mirror_semaphore_writes.clear();
    semaphore_writes_limit = 1024;
    mirror_semaphore_writes_limit = 1024;
    syncpoint_writes.fill(SemaphoreWrite{});
    writes.Reset();
    std::ranges::fill(async_writes, u64{0});
    any_async_write = false;
    cb_words.clear();
    cb_words_lost = 0;
    note_memory = nullptr;
    note_page = ~GPUVAddr{0};
    published_local = 0;
    consumed_cache = 0;
    repeat_end = ~u64{0};
    instance_pair_end = ~u64{0};
    publish_every = PublishEvery;
    front_engine = nullptr;
    cb_data_engine = nullptr;
    cb_data_memory = nullptr;
    cb_data_start_addr = 0;
    cb_data_effect = Effect::None;
    cb_data_count = 0;
    cb_data_slot_mask = 0;
    cb_data_slot_last.fill(0);
    back_engine = nullptr;
    front_macros = false;
    published.store(0, std::memory_order_relaxed);
    consumed.store(0, std::memory_order_relaxed);
    played.store(0, std::memory_order_relaxed);
    back_waiting.store(false, std::memory_order_relaxed);
    back_idle.store(false, std::memory_order_relaxed);
    front_sleep.Reset();
    render_overlap_entries = 0;
    render_joins = 0;
    render_unlent_clears = 0;
    render_lent_clears = 0;
    render_unlent_draws = 0;
    render_lent_draws = 0;
    render_lends = 0;
    blocked_entries = {};
    blocked_entry_count = 0;
    acquired_release.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock lock{fenced_mutex};
        fenced_entries.clear();
        fenced_sealed = 0;
    }
    fenced_landed.store(0, std::memory_order_release);
    for (auto& slot : fenced_granules) {
        slot.store(0, std::memory_order_relaxed);
    }
    for (auto& slot : fenced_pages) {
        slot.store(0, std::memory_order_relaxed);
    }
    last_entry_start = 0;
}

u64* GpuSplit::ReserveSlow(size_t words) {
    size_t index = write_position & RingMask;
    if (index + words > RingWords) {
        const size_t rest = RingWords - index;
        WaitForSpace(rest);
        ring[index] = static_cast<u64>(Kind::Wrap);
        write_position += rest;
        index = 0;
    }
    WaitForSpace(words);
    return &ring[index];
}

void GpuSplit::WaitForSpace(size_t words) {
    if (write_position + words - consumed_cache <= RingWords) {
        return;
    }
    Publish();
    Nx2Profile::Scope scope{Nx2Profile::Zone::SplitDrain};
    const u64 target = write_position + words - RingWords;
    for (u32 spins = 0;; ++spins) {
        consumed_cache = FrontPosition(std::memory_order_acquire);
        if (consumed_cache >= target) {
            return;
        }
        if (spins < 1024 && target - consumed_cache <= 2048) {
            Pause();
        } else {
            SleepForBack(target);
        }
    }
}

void GpuSplit::Publish() {
    FlushCbData();
    if (published_local == write_position) {
        return;
    }
    published_local = write_position;
    publish_every = std::min<size_t>(publish_every * 2, PublishEvery);
    published.store(write_position, std::memory_order_seq_cst);
    NotifyBack();
}

void GpuSplit::RequestIdleHook() {
    hook_requested.store(true, std::memory_order_seq_cst);
    NotifyBack();
}

void GpuSplit::SettleIdleBack() {
    if (!active || hook_requested.load(std::memory_order_relaxed) || BackQuiet() ||
        consumed.load(std::memory_order_acquire) < write_position) {
        return;
    }
    RequestIdleHook();
}

void GpuSplit::NotifyBack() {
    if (back_waiting.load(std::memory_order_seq_cst)) {
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
    }
}

void GpuSplit::Drain(DrainSite site) {
    if (!active) {
        return;
    }
    FlushCbData();
    const bool on_engine = UsesEngine(site);
    const auto reached = [&] {
        return on_engine ? ReachedOnEngine(write_position, std::memory_order_acquire)
                         : consumed_cache >= write_position;
    };
    consumed_cache = FrontPosition(std::memory_order_acquire);
    if (reached() && BackQuiet()) {
        return;
    }
    Publish();
    hook_requested.store(true, std::memory_order_release);
    Nx2Profile::Scope scope{Nx2Profile::Zone::SplitDrain};
    const u64 start = Nx2Profile::Enabled() ? Nx2Profile::Now() : 0;
    bool hook_asked = false;
    for (u32 spins = 0;; ++spins) {
        consumed_cache = FrontPosition(std::memory_order_acquire);
        if (reached()) {
            if (BackQuiet()) {
                publish_every = 8;
                Nx2Profile::AddDrain(site, start);
                return;
            }
            if (!hook_asked) {
                RequestIdleHook();
                hook_asked = true;
            }
            if (reached() && !hook_requested.load(std::memory_order_relaxed)) {
                hook_requested.store(true, std::memory_order_release);
            }
            if (spins < 1024) {
                Pause();
            } else {
                SleepForBack(write_position, true, on_engine);
            }
            continue;
        }
        Backoff(spins, write_position, on_engine);
    }
}

void GpuSplit::WaitForPending(DrainSite site) {
    static constexpr bool ordered = true;
    if (!active) {
        return;
    }
    FlushCbData();
    if (ordered) {
        WaitFor(write_position, site);
    } else {
        Drain(site);
    }
}

bool GpuSplit::NotePlacedWriter(DAddr device_begin, u64 size) {
    if (size == 0) {
        return true;
    }
    if (device_begin + size < device_begin) {
        return false;
    }
    last_any_write = (std::max)(last_any_write, write_position);
    writes.Write(device_begin, device_begin + size, write_position, WriteKind::Other);
    return true;
}

bool GpuSplit::NotePlacedWriter(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size) {
    if (size == 0) {
        return true;
    }
    if (address + size < address || last_function_position > consumed_cache) {
        return false;
    }
    if (address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
        Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + size) {
        return false;
    }
    GPUVAddr current = address;
    u64 remaining = size;
    while (remaining != 0) {
        const size_t request = static_cast<size_t>(
            (std::min)(remaining, static_cast<u64>((std::numeric_limits<size_t>::max)())));
        const size_t contiguous = memory.MaxContinuousRange(current, request);
        if (contiguous == 0) {
            return false;
        }
        const size_t chunk = (std::min)(contiguous, request);
        const auto device = memory.GpuToCpuAddress(current);
        if (!device || !NotePlacedWriter(*device, chunk)) {
            return false;
        }
        current += chunk;
        remaining -= chunk;
    }
    return true;
}

bool GpuSplit::WaitForWriters() {
    FlushCbData();
    return WaitFor(std::min(last_writer_position, write_position), DrainSite::ListWriters);
}

bool GpuSplit::WaitForSync() {
    FlushCbData();
    return WaitFor(std::min(last_sync_position, write_position), DrainSite::ListSync);
}

bool GpuSplit::WaitFor(u64 target, DrainSite site) {
    FlushCbData();
    const bool on_engine = UsesEngine(site);
    consumed_cache = FrontPosition(std::memory_order_acquire);
    if (Reached(target, on_engine, std::memory_order_acquire)) {
        return false;
    }
    wait_target.store(target, std::memory_order_seq_cst);
    Publish();
    const u64 start = Nx2Profile::Enabled() ? Nx2Profile::Now() : 0;
    for (u32 spins = 0;; ++spins) {
        consumed_cache = FrontPosition(std::memory_order_acquire);
        if (Reached(target, on_engine, std::memory_order_acquire)) {
            wait_target.store(~u64{0}, std::memory_order_relaxed);
            Nx2Profile::AddDrain(site, start);
            return true;
        }
        Backoff(spins, target, on_engine);
    }
}

void GpuSplit::Backoff(u32 spins, u64 target, bool on_engine) {
    if (spins < 1024 && consumed_cache < target && target - consumed_cache <= 2048) {
        Pause();
        return;
    }
    SleepForBack(target, false, on_engine);
}

void GpuSplit::SleepForBack(u64 target, bool wait_for_idle, bool on_engine) {
    if (!Nx2Perf::On(Nx2Perf::Opt::FrontSleep) || !back_running.load(std::memory_order_acquire)) {
        std::this_thread::yield();
        return;
    }
    front_sleep.Sleep({target, wait_for_idle, on_engine}, [this](const FrontSleep::For& wait) {
        return !back_running.load(std::memory_order_seq_cst) ||
               (Reached(wait.target, wait.on_engine, std::memory_order_seq_cst) &&
                (!wait.idle || back_quiet.load(std::memory_order_seq_cst)));
    });
}

bool GpuSplit::SiteOnEngine(DrainSite site) noexcept {
    switch (site) {
    case DrainSite::MacroDmaRead:
    case DrainSite::MacroDmaWrites:
    case DrainSite::SemaphoreFlush:
    case DrainSite::ListWriters:
    case DrainSite::ListSync:
    case DrainSite::ListFlush:
        return true;
    default:
        return false;
    }
}

bool GpuSplit::ReachedOnEngine(u64 target, std::memory_order order) const {
    if (consumed.load(order) < target) {
        return false;
    }
    const u64 mark = guest_write_op.load(std::memory_order_acquire);
    if (mark == 0) {
        return true;
    }
    if (mark - 1 < target) {
        return played.load(order) > mark - 1;
    }
    return played.load(order) >= target;
}

void GpuSplit::SwitchEngine(Tegra::Engines::EngineInterface* engine) {
    if (cb_data_count != 0 && cb_data_engine != engine) {
        FlushCbData();
    }
    front_engine = engine;
    u64* const entry = Reserve(2);
    entry[0] = static_cast<u64>(Kind::Engine);
    entry[1] = reinterpret_cast<u64>(engine);
    Commit(2, Effect::None);
}

void GpuSplit::MultiMethod(Tegra::Engines::EngineInterface* engine, u32 method, const u32* words,
                           u32 amount, u32 methods_pending, const GPUVAddr* segment,
                           Effect effect) {
    FlushCbData();
    SelectEngine(engine);
    while (amount > 0) {
        const u32 piece = std::min(amount, MaxMultiWords);
        const size_t head = segment != nullptr ? 3 : 2;
        const size_t size = head + (piece + 1) / 2;
        u64* const entry = Reserve(size);
        entry[0] = static_cast<u64>(Kind::Multi) | (segment != nullptr ? HasSegment : 0) |
                   (u64{method & 0xffff} << 8) | (u64{piece} << 32);
        entry[1] = methods_pending;
        if (segment != nullptr) {
            entry[2] = *segment;
        }
        entry[size - 1] = 0;
        std::memcpy(entry + head, words, size_t{piece} * sizeof(u32));
        Commit(size, effect);
        words += piece;
        amount -= piece;
        methods_pending -= piece;
    }
}

void GpuSplit::DeferFunction(std::function<void()>&& func, Effect effect, u64 flags) {
    auto* const heap = new std::function<void()>(std::move(func));
    Defer([heap] {
        (*heap)();
        delete heap;
    }, effect, flags);
    if (effect == Effect::Unknown) {
        last_function_position = write_position;
    }
}

bool GpuSplit::NoteWrite(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                         WriteKind kind) {
    if (size == 0) {
        return false;
    }
    FlushCbData();
    constexpr u64 MaxNotedBytes = u64{16} << 20;
    const bool sparse = address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
                        Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + size;
    if (size > MaxNotedBytes || address + size < address) {
        NoteUnplacedWrite();
        return false;
    }
    if (last_function_position > consumed_cache || sparse) {
        NoteAnyWrite();
        return false;
    }
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < address + size; page += 0x1000) {
        if (&memory != note_memory || page != note_page || note_function != last_function_position) {
            const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
            if (!device) {
                note_memory = nullptr;
                NoteAnyWrite();
                return false;
            }
            note_memory = &memory;
            note_page = page;
            note_device = *device & page_mask;
            note_function = last_function_position;
        }
        const u64 begin = std::max(page, address);
        const u64 end = std::min(page + 0x1000, address + size);
        writes.Write(note_device + (begin - page), note_device + (end - page), write_position, kind);
    }
    return true;
}

bool GpuSplit::NoteSemaphoreRelease(const Tegra::MemoryManager& memory, GPUVAddr address,
                                    u64 size) {
    if (size == 0) {
        return false;
    }
    const bool sparse = address < Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed) &&
                        Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed) < address + size;
    if (address + size < address || sparse || last_function_position > consumed_cache) {
        NoteAnyWrite();
        return false;
    }
    bool noted = false;
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < address + size; page += 0x1000) {
        const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
        if (!device) {
            continue;
        }
        const u64 begin = *device + (std::max(page, address) - page);
        const u64 end = *device + (std::min(page + 0x1000, address + size) - page);
        writes.Write(begin, end, write_position, WriteKind::Semaphore);
        noted = true;
    }
    return noted;
}

void GpuSplit::NoteWriteAt(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                           u64 position) {
    if (size == 0) {
        return;
    }
    constexpr u64 MaxNotedBytes = u64{16} << 20;
    if (size > MaxNotedBytes || address + size < address) {
        NoteUnplacedWrite();
        return;
    }
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < address + size; page += 0x1000) {
        const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
        if (!device) {
            continue;
        }
        const u64 begin = *device + (std::max(page, address) - page);
        const u64 end = *device + (std::min(page + 0x1000, address + size) - page);
        writes.WriteAt(begin, end, position, write_position, WriteKind::Other);
    }
}

void GpuSplit::NoteCacheWrite() {
    last_any_write = (std::max)(last_any_write, write_position);
    writes.CacheWrite(write_position);
}

void GpuSplit::NoteUnplacedWrite() {
    last_unplaced_write = (std::max)(last_unplaced_write, write_position);
    last_any_write = (std::max)(last_any_write, write_position);
    writes.UnplacedWrite(write_position);
}

void GpuSplit::NoteAnyWrite() {
    last_unplaced_write = (std::max)(last_unplaced_write, write_position);
    last_mapping_change = (std::max)(last_mapping_change, write_position);
    last_any_write = (std::max)(last_any_write, write_position);
    writes.UnplacedWrite(write_position);
}

u64 GpuSplit::MemoryWritesTarget(const Tegra::MemoryManager& memory, GPUVAddr address,
                                 u64 size) const {
    u64 target = (std::max)(last_unplaced_write, writes.LastUnknown());
    if (size == 0 || address + size < address) {
        return (std::min)(target, write_position);
    }
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < address + size; page += 0x1000) {
        const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
        if (!device) {
            continue;
        }
        const u64 begin = *device + (std::max(page, address) - page);
        const u64 end = *device + (std::min(page + 0x1000, address + size) - page);
        target = (std::max)(target, writes.LastWriteTo(begin, end));
    }
    return (std::min)(target, write_position);
}

u64 GpuSplit::OtherWritesTarget(const Tegra::MemoryManager& memory, GPUVAddr address) const {
    u64 target = (std::max)(last_unplaced_write, writes.LastUnknown());
    const GPUVAddr end_address = address + sizeof(u32);
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    for (GPUVAddr page = address & page_mask; page < end_address; page += 0x1000) {
        const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
        if (!device) {
            continue;
        }
        const u64 begin = *device + (std::max(page, address) - page);
        const u64 end = *device + (std::min(page + 0x1000, end_address) - page);
        target = (std::max)(
            target, writes.LastWriteToExcluding(begin, end, WriteKind::Semaphore));
    }
    return (std::min)(target, write_position);
}

bool GpuSplit::WaitForWrites(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size) {
    return WaitFor((std::min)(MemoryWritesTarget(memory, address, size), write_position),
                   DrainSite::MacroDmaWrites);
}

GpuSplit::Landing GpuSplit::ReportLanding(bool fence_flagged) {
    return fence_flagged || Settings::IsGPULevelHigh() ? Landing::Fenced : Landing::AtRun;
}

GpuSplit::Landing GpuSplit::FenceLanding() {
    const bool delayed = Settings::IsGPUFenceBehaviorDefault()
                             ? Settings::IsGPULevelHigh()
                             : Settings::IsGPUFenceBehaviorBalanced() ||
                                   Settings::IsGPUFenceBehaviorAccurate();
    return delayed ? Landing::Fenced : Landing::AtRun;
}

bool GpuSplit::UnnotedReleasesLanded() const {
    return fenced_landed.load(std::memory_order_acquire) >= unnoted_releases_position;
}

void GpuSplit::NoteRelease(const Tegra::MemoryManager& memory, GPUVAddr address, u64 size,
                            u32 value, bool synchronous, bool mirror) {
    const bool noted = NoteSemaphoreRelease(memory, address, size);
    if (const auto device = memory.GpuToCpuAddress(address)) {
        const bool known = AcquireKnownReleaseEnabled() && noted && (address & 3) == 0;
        const bool fenced = known && !synchronous;
        if (known) {
            writes.Release(*device, write_position, value);
            if (size >= sizeof(u64)) {
                writes.Release(*device + sizeof(u32), write_position, 0);
            }
            if (fenced) {
                NoteAsyncWrite(*device, size);
            }
        } else {
            NoteAsyncWrite(*device, size);
        }
        const auto note = [&](u64 word, u32 payload, bool known_word) {
            if (mirror) {
                NoteMirrorSemaphoreWrite(word, payload, known_word, fenced);
            } else {
                NoteSemaphoreWrite(word, payload, known_word, false,
                                   fenced ? Landing::Fenced : Landing::AtRun);
            }
        };
        note(*device, value, known);
        if (size >= 2 * sizeof(u32)) {
            note(*device + sizeof(u32), 0, known);
        }
        for (u64 offset = 2 * sizeof(u32); offset < size; offset += sizeof(u32)) {
            note(*device + offset, 0, false);
        }
    }
}

void GpuSplit::NoteSemaphoreWriteTo(std::unordered_map<u64, SemaphoreWrite>& writes_map,
                                    size_t& writes_limit, u64 device_address, u32 payload,
                                    bool known, bool at_least, Landing landing) {
    if ((device_address & 3) != 0) {
        const u64 word = device_address & ~u64{3};
        NoteSemaphoreWriteTo(writes_map, writes_limit, word, 0, false, false, landing);
        NoteSemaphoreWriteTo(writes_map, writes_limit, word + sizeof(u32), 0, false, false,
                             landing);
        return;
    }
    if (writes_map.size() >= writes_limit) {
        const u64 front_pos = FrontPosition(std::memory_order_acquire);
        const u64 landed = fenced_landed.load(std::memory_order_acquire);
        std::erase_if(writes_map, [front_pos, landed](const auto& entry) {
            const SemaphoreWrite& write = entry.second;
            return write.position <= front_pos && (!write.fenced || landed > write.entry);
        });
        writes_limit = std::max<size_t>(1024, writes_map.size() * 2);
    }
    const u64 word = device_address & ~u64{3};
    SemaphoreWrite write{write_position, EntryTag(last_entry_start), payload, known, at_least,
                         landing == Landing::Fenced};
    auto [it, inserted] = writes_map.try_emplace(word, write);
    if (!inserted) {
        const SemaphoreWrite& previous = it->second;
        const u64 front_pos = FrontPosition(std::memory_order_acquire);
        const u64 landed = fenced_landed.load(std::memory_order_acquire);
        const bool previous_in_memory =
            previous.position <= front_pos && (!previous.fenced || landed > previous.entry);
        if (!write.fenced && previous.fenced && !previous_in_memory) {
            write.entry = previous.entry;
            write.known = false;
            write.at_least = false;
            write.fenced = true;
        }
        it->second = write;
    }
}

void GpuSplit::NoteSemaphoreWrite(u64 device_address, u32 payload, bool known, bool at_least,
                                  Landing landing) {
    NoteSemaphoreWriteTo(semaphore_writes, semaphore_writes_limit, device_address, payload, known,
                         at_least, landing);
}

void GpuSplit::NoteMirrorSemaphoreWrite(u64 device_address, u32 payload, bool known, bool fenced) {
    NoteSemaphoreWriteTo(mirror_semaphore_writes, mirror_semaphore_writes_limit, device_address,
                         payload, known, false, fenced ? Landing::Fenced : Landing::AtRun);
}

std::optional<GpuSplit::QueuedSemaphoreWrite> GpuSplit::QueuedSemaphoreWriteAt(
    u64 device_address) const {
    const u64 word = device_address & ~u64{3};
    std::optional<QueuedSemaphoreWrite> result;
    const auto consider = [&](const auto& writes_map) {
        const auto it = writes_map.find(word);
        if (it == writes_map.end()) {
            return;
        }
        const SemaphoreWrite& write = it->second;
        if (InMemory(write)) {
            return;
        }
        if (!result || write.position > result->position ||
            (write.position == result->position && !write.known)) {
            result = QueuedSemaphoreWrite{write.payload, write.known, write.at_least, write.fenced,
                                          write.position, write.entry};
        }
    };
    consider(semaphore_writes);
    consider(mirror_semaphore_writes);
    return result;
}

std::optional<GpuSplit::QueuedSemaphoreWrite> GpuSplit::QueuedMirrorSemaphoreWriteAt(
    u64 device_address) const {
    const u64 word = device_address & ~u64{3};
    const auto it = mirror_semaphore_writes.find(word);
    if (it == mirror_semaphore_writes.end()) {
        return std::nullopt;
    }
    const SemaphoreWrite& write = it->second;
    if (InMemory(write)) {
        return std::nullopt;
    }
    return QueuedSemaphoreWrite{write.payload, write.known, write.at_least, write.fenced,
                                write.position, write.entry};
}

void GpuSplit::NoteSyncpointIncrement(u32 id, Landing landing) {
    if (id >= NumTrackedSyncpoints) {
        return;
    }
    SemaphoreWrite write{
        .position = write_position,
        .entry = EntryTag(last_entry_start),
        .payload = 0,
        .known = false,
        .at_least = false,
        .fenced = landing == Landing::Fenced,
    };
    SemaphoreWrite& slot = syncpoint_writes[id];
    if (!write.fenced && slot.fenced && !InMemory(slot)) {
        write.entry = slot.entry;
        write.fenced = true;
    }
    slot = write;
}

bool GpuSplit::SyncpointIncrementLanded(u32 id) const {
    return id < NumTrackedSyncpoints && InMemory(syncpoint_writes[id]);
}

std::optional<GpuSplit::SettledWord> GpuSplit::SettledWordAt(
    const Tegra::MemoryManager& memory, GPUVAddr address, u64 device_address,
    AcquireUnsettled& why, std::optional<u32>* cache_only_value, bool* fenced_ran,
    u64* unsettled_target, std::optional<u32>* current_word) const {
    if ((device_address & (sizeof(u32) - 1)) != 0) {
        why = AcquireUnsettled::Unknown;
        return std::nullopt;
    }
    if (memory.OverlapsSyncpointShim(address, sizeof(u32))) {
        const auto syncpoint_id = memory.SyncpointShimId(address);
        if (!syncpoint_id || !InMemory(syncpoint_writes[*syncpoint_id])) {
            why = AcquireUnsettled::Elsewhere;
            return std::nullopt;
        }
        return SettledWord{memory.Read<u32>(address), std::nullopt};
    }
    if (!UnnotedReleasesLanded()) {
        why = AcquireUnsettled::Unnoted;
        return std::nullopt;
    }
    const u64 other_target = OtherWritesTarget(memory, address);
    const bool queue_semaphore_page = Tegra::Nx2InSemaphoreFirstPage(address);
    const u64 any_target =
        queue_semaphore_page ? other_target : (std::min)(last_any_write, write_position);
    const auto queued = QueuedSemaphoreWriteAt(device_address);
    if (queued && (!queued->known || queued->at_least)) {
        why = AcquireUnsettled::Unknown;
        return std::nullopt;
    }
    const bool other_unsettled =
        !Ran(other_target) && (!queued || queued->position < other_target);
    const bool any_unsettled = !Ran(any_target) && (!queued || queued->position < any_target);
    const bool gpu_written = Tegra::Nx2MayBeGpuWritten(device_address, sizeof(u32));
    if (other_unsettled || any_unsettled || gpu_written) {
        if (!gpu_written) {
            if (unsettled_target != nullptr) {
                *unsettled_target =
                    (std::max)(other_unsettled ? other_target : u64{0},
                               any_unsettled ? any_target : u64{0});
            }
            if (current_word != nullptr && (!queued || !queued->fenced)) {
                if (queued) {
                    *current_word = queued->payload;
                } else {
                    *current_word = memory.Read<u32>(address);
                }
            }
        }
        if (cache_only_value != nullptr && !other_unsettled && !gpu_written && any_unsettled &&
            (!queued || !queued->fenced)) {
            if (queued) {
                *cache_only_value = queued->payload;
            } else {
                *cache_only_value = memory.Read<u32>(address);
            }
        }
        why = AcquireUnsettled::Writes;
        return std::nullopt;
    }
    if (queued) {
        if (queued->fenced) {
            if (fenced_ran != nullptr) {
                *fenced_ran = Ran(queued->position);
            }
            if (unsettled_target != nullptr) {
                *unsettled_target = queued->position;
            }
            if (current_word != nullptr) {
                *current_word = memory.Read<u32>(address);
            }
            why = AcquireUnsettled::Fenced;
            return std::nullopt;
        }
        return SettledWord{queued->payload, queued->position};
    }
    return SettledWord{memory.Read<u32>(address), std::nullopt};
}

void GpuSplit::NoteFencedWrite(DAddr device_address, u64 size) {
    if (!on_back_thread || size == 0) {
        return;
    }
    const u64 tag = EntryTag(back_entry_start) + 1;
    const auto note = [&](FencedSlots& slots, u64 bits) {
        for (u64 i = device_address >> bits; i <= (device_address + size - 1) >> bits; ++i) {
            slots[i % slots.size()].store(tag, std::memory_order_relaxed);
        }
    };
    note(fenced_granules, FencedGranuleBits);
    note(fenced_pages, FencedPageBits);
}

bool GpuSplit::AcquiredReleaseMayLandOn(const Tegra::MemoryManager& memory, GPUVAddr address,
                                        u64 size) const {
    if (size == 0) {
        return false;
    }
    const u64 landed = fenced_landed.load(std::memory_order_acquire);
    const u64 acquired = acquired_release.load(std::memory_order_relaxed);
    if (landed >= acquired) {
        return false;
    }
    bool found = false;
    constexpr GPUVAddr page_size = 0x1000;
    const GPUVAddr end = address + size;
    for (GPUVAddr page = address & ~GPUVAddr{page_size - 1}; page < end && !found;
         page += page_size) {
        const std::optional<DAddr> device = memory.GpuToCpuAddress(page);
        if (!device) {
            continue;
        }
        const GPUVAddr begin_gpu = (std::max)(page, address);
        const GPUVAddr end_gpu = (std::min)(page + page_size, end);
        const DAddr begin = *device + (begin_gpu - page);
        const DAddr last = *device + (end_gpu - page) - 1;
        const u32 page_slot = static_cast<u32>((begin >> FencedPageBits) % fenced_pages.size());
        if (fenced_pages[page_slot].load(std::memory_order_relaxed) <= landed) {
            continue;
        }
        for (u64 i = begin >> FencedGranuleBits; !found && i <= last >> FencedGranuleBits; ++i) {
            if (fenced_granules[i % fenced_granules.size()].load(std::memory_order_relaxed) >
                landed) {
                found = true;
            }
        }
    }
    return found;
}

GpuSplit::FencedHold GpuSplit::TrackFencedWrite() {
    const bool playing = PlayingUnlent() && playing_position != ~u64{0};
    if (!OnBackThread() && !playing) {
        return {};
    }
    std::scoped_lock lock{fenced_mutex};
    const u64 entry = EntryTag(playing ? playing_position : back_entry_start);
    auto it = FindHeldEntry(entry);
    if (it == fenced_entries.end() || it->tag != entry) {
        const u64 tag = (std::max)(entry, fenced_sealed);
        it = FindHeldEntry(tag);
        if (it == fenced_entries.end() || it->tag != tag) {
            it = fenced_entries.insert(it, {tag, 0});
        }
    }
    ++it->holds;
    return FencedHold{this, it->tag};
}

void GpuSplit::TrackFencedWrite(FencedHold& hold) {
    if (!hold) {
        hold = TrackFencedWrite();
        return;
    }
    const bool playing = PlayingUnlent() && playing_position != ~u64{0};
    if (!OnBackThread() && !playing) {
        return;
    }
    const u64 entry = EntryTag(playing ? playing_position : back_entry_start);
    if (entry >= hold.tag) {
        return;
    }
    std::scoped_lock lock{fenced_mutex};
    const auto held = FindHeldEntry(entry);
    if (held == fenced_entries.end() || held->tag != entry) {
        return;
    }
    ++held->holds;
    if (const auto old = FindHeldEntry(hold.tag);
        old != fenced_entries.end() && old->tag == hold.tag) {
        --old->holds;
    }
    hold.tag = entry;
}

std::deque<GpuSplit::HeldEntry>::iterator GpuSplit::FindHeldEntry(u64 tag) {
    return std::lower_bound(fenced_entries.begin(), fenced_entries.end(), tag,
                            [](const HeldEntry& held, u64 value) { return held.tag < value; });
}

void GpuSplit::ReleaseFencedWrite(u64 tag) {
    std::scoped_lock lock{fenced_mutex};
    const auto it = FindHeldEntry(tag);
    if (it == fenced_entries.end() || it->tag != tag) {
        return;
    }
    --it->holds;
    PublishFencedLanded();
}

void GpuSplit::SealFencedEntries(u64 position) {
    std::scoped_lock lock{fenced_mutex};
    fenced_sealed = EntryTag(position);
    PublishFencedLanded();
}

void GpuSplit::PublishFencedLanded() {
    while (!fenced_entries.empty() && fenced_entries.front().holds == 0) {
        fenced_entries.pop_front();
    }
    const u64 landed = fenced_entries.empty()
                           ? fenced_sealed
                           : (std::min)(fenced_sealed, fenced_entries.front().tag);
    fenced_landed.store(landed, std::memory_order_release);
}

void GpuSplit::LandAcquiredReleases(VideoCore::RasterizerInterface& rasterizer) {
    if (AcquiredReleasesLanded()) {
        return;
    }
    if (!OnBackThread()) {
        Run([this, &rasterizer] { LandAcquiredReleases(rasterizer); }, DrainSite::FenceRelease);
        return;
    }
    rasterizer.ReleaseFences(true);
}

void GpuSplit::LandAcquiredReleases(VideoCore::RasterizerInterface& rasterizer,
                                    const Tegra::MemoryManager& memory, GPUVAddr address, u64 size) {
    if (AcquiredReleasesLanded() || !AcquiredReleaseMayLandOn(memory, address, size)) {
        return;
    }
    if (!OnBackThread()) {
        Run([this, &rasterizer, &memory, address, size] {
            LandAcquiredReleases(rasterizer, memory, address, size);
        }, DrainSite::FenceRelease);
        return;
    }
    rasterizer.ReleaseFences(true);
}

void GpuSplit::NoteConstBufferWrite(const Tegra::MemoryManager& memory, GPUVAddr address,
                                    const u32* words, u32 count, u32 stored) {
    FlushCbData();
    const bool noted =
        NoteWrite(memory, address, u64{count} * sizeof(u32), WriteKind::ConstantBuffer);
    if (!noted || stored == 0 || !Nx2Perf::On(Nx2Perf::Opt::MacroReadCbOverlay)) {
        return;
    }
    if ((address & 3) != 0 || cb_words.size() + stored > MaxConstBufferWords) {
        cb_words_lost = write_position;
        return;
    }
    constexpr GPUVAddr page_mask = ~GPUVAddr{0xfff};
    GPUVAddr page = ~GPUVAddr{0};
    u64 device_page = 0;
    for (u32 i = 0; i < stored; ++i) {
        const GPUVAddr word_address = address + u64{i} * sizeof(u32);
        if ((word_address & page_mask) != page) {
            page = word_address & page_mask;
            if (&memory == note_memory && page == note_page) {
                device_page = note_device;
            } else if (const std::optional<DAddr> device = memory.GpuToCpuAddress(page)) {
                device_page = *device & page_mask;
            } else {
                cb_words_lost = write_position;
                return;
            }
        }
        cb_words.push_back({device_page + (word_address & 0xfff), write_position, words[i]});
    }
}

void GpuSplit::OverlayConstBufferWords(u64 consumed_position, u64 begin, u64 size,
                                       u8* out) const {
    const u64 end = begin + size;
    const auto first = std::upper_bound(
        cb_words.begin(), cb_words.end(), consumed_position,
        [](u64 position, const ConstBufferWord& word) { return position < word.position; });
    for (auto it = first; it != cb_words.end(); ++it) {
        const ConstBufferWord& word = *it;
        const u64 low = (std::max)(word.device, begin);
        const u64 high = (std::min)(word.device + sizeof(u32), end);
        if (low < high) {
            std::memcpy(out + (low - begin),
                        reinterpret_cast<const u8*>(&word.value) + (low - word.device),
                        high - low);
        }
    }
}

u64 GpuSplit::SettleWrites() {
    FlushCbData();
    WaitFor((std::min)(last_function_position, write_position), DrainSite::Map);
    return RetireWrites();
}

u64 GpuSplit::RetireWrites() {
    consumed_cache = consumed.load(std::memory_order_acquire);
    writes.Retire(consumed_cache);
    while (!cb_words.empty() && cb_words.front().position <= consumed_cache) {
        cb_words.pop_front();
    }
    return consumed_cache;
}

void GpuSplit::ExecuteRepeated(u64 head) {
    using Tegra::Engines::Maxwell3D;
    auto* const maxwell3d = static_cast<Maxwell3D*>(back_engine);
    Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
    maxwell3d->ConsumeSink(*system);
    maxwell3d->CallMethod(*system, static_cast<u32>((head >> 8) & 0xffff),
                          static_cast<u32>(head >> 32), (head & IsLast) != 0);
    maxwell3d->draw_manager.AddInstances(*maxwell3d,
                                         static_cast<u32>((head & RepeatMask) >> 24));
}

void GpuSplit::VerifyRepeat(u64 head) {
    const u64 word = head & ~Repeatable;
    if ((head & Repeatable) != 0) {
        ++verify_mergeable;
        if (verify_previous != word) {
            static std::atomic<u64> differences{};
            const u64 count = differences.fetch_add(1, std::memory_order_relaxed) + 1;
            ++verify_mismatches;
            if (count <= 64) {
                LOG_ERROR(HW_GPU,
                          "Nx2Perf draw_begin_coalesce: mergeable entry {:#x} after {:#x}, not "
                          "the same draw.begin ({} so far)",
                          head, verify_previous, count);
            }
        }
        if ((verify_mergeable & 1023) == 0) {
            const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count());
            if (verify_report_ns == 0) {
                verify_report_ns = now;
            } else if (now - verify_report_ns >= 1'000'000'000) {
                const double seconds = static_cast<double>(now - verify_report_ns) / 1e9;
                LOG_INFO(HW_GPU,
                         "Nx2Perf draw_begin_coalesce: {:.0f} mergeable draw.begin entries/s, {} "
                         "not after the same one",
                         static_cast<double>(verify_mergeable) / seconds, verify_mismatches);
                verify_report_ns = now;
                verify_mergeable = 0;
                verify_mismatches = 0;
            }
        }
    }
    verify_previous = word;
}

GpuSplit::Kind GpuSplit::MethodKind(const Tegra::Engines::EngineInterface* engine, u32 method,
                                    bool has_segment) {
    static constexpr bool tag_state = true;
    static constexpr bool tag_maxwell = true;
    using Tegra::Engines::Maxwell3D;
    if (tag_state && engine->fast_maxwell3d && !has_segment && method < Maxwell3D::Regs::NUM_REGS &&
        !engine->execution_mask[method] && !Nx2Perf::Verify()) {
        return Kind::StateMethod;
    }
    if (tag_maxwell && engine->fast_maxwell3d && !has_segment &&
        method < Maxwell3D::Regs::NUM_REGS && engine->execution_mask[method] &&
        !Nx2Perf::Verify()) {
        return Kind::MaxwellMethod;
    }
    return Kind::Method;
}

void GpuSplit::StateMethodRun(Tegra::Engines::EngineInterface* engine, u32 method,
                              const u32* arguments, u32 count, Effect effect) {
    if (count == 0) {
        return;
    }
    FlushCbData();
    DEBUG_ASSERT(count <= 64);
    if (count < 2 || !WritePipeEnabled() ||
        MethodKind(engine, method, false) != Kind::StateMethod) {
        for (u32 i = 0; i < count; ++i) {
            Method(engine, method + i, arguments[i], true, nullptr, effect);
        }
        return;
    }
    SelectEngine(engine);
    const size_t words = 1 + (count + 1) / 2;
    u64* const entry = Reserve(words);
    entry[0] = static_cast<u64>(Kind::StateBlock) | (u64{method} << 8) | (u64{count} << 32);
    entry[words - 1] = 0;
    std::memcpy(entry + 1, arguments, size_t{count} * sizeof(u32));
    Commit(words, effect);
}

void GpuSplit::CbDataWrite(Tegra::Engines::EngineInterface* engine,
                           const Tegra::MemoryManager& memory, u32 slot, GPUVAddr gpu_addr,
                           u32 value, Effect effect) {
    DEBUG_ASSERT(slot < 16);
    if (cb_data_count != 0 &&
        (engine != cb_data_engine || cb_data_count == MaxCbWords ||
         gpu_addr != cb_data_start_addr + u64{cb_data_count} * sizeof(u32))) {
        FlushCbDataSlow();
    }
    if (cb_data_count == 0) {
        cb_data_engine = engine;
        cb_data_memory = &memory;
        cb_data_start_addr = gpu_addr;
        cb_data_effect = effect;
        cb_data_slot_last.fill(0);
        cb_data_slot_mask = 0;
    } else {
        cb_data_effect = SplitWriteTracker::Combine(cb_data_effect, effect);
    }
    const u32 index = cb_data_count++;
    cb_data_words[index] = value;
    cb_data_slot_mask |= static_cast<u16>(1u << slot);
    cb_data_slot_last[slot] = static_cast<u8>(index);
}

void GpuSplit::FlushCbDataSlow() {
    const u32 count = std::exchange(cb_data_count, 0);
    const u16 slot_mask = std::exchange(cb_data_slot_mask, u16{0});
    auto* const engine = cb_data_engine;
    const auto* const memory = cb_data_memory;
    const GPUVAddr start_addr = cb_data_start_addr;
    const Effect effect = cb_data_effect;
    cb_data_effect = Effect::None;
    if (engine != front_engine) [[unlikely]] {
        SwitchEngine(engine);
    }
    const size_t size = 3 + (count + 1) / 2;
    u64* const entry = Reserve(size);
    entry[0] = static_cast<u64>(Kind::CbData) | (u64{slot_mask} << 16) | (u64{count} << 32);
    std::memcpy(entry + 1, cb_data_slot_last.data(), sizeof(cb_data_slot_last));
    entry[size - 1] = 0;
    std::memcpy(entry + 3, cb_data_words.data(), size_t{count} * sizeof(u32));
    Commit(size, effect);
    NoteConstBufferWrite(*memory, start_addr, cb_data_words.data(), count, count);
}

size_t GpuSplit::Execute(const u64* entry, size_t words) {
    if (verify_repeats) [[unlikely]] {
        VerifyRepeat(entry[0]);
    }
    return ExecuteImpl(entry, words);
}

YUZU_NO_INLINE size_t GpuSplit::ExecuteImpl(const u64* entry, size_t words) {
    using Tegra::Engines::Maxwell3D;
    const u64 head = entry[0];
    const auto entry_kind = static_cast<Kind>(head & 0xf);
    const u32 entry_method = static_cast<u32>((head >> 8) & 0xffff);
    const bool terminal_draw =
        render_follower && back_engine != nullptr && back_engine->reports_fast_draw_breaks &&
        (entry_kind == Kind::Method || entry_kind == Kind::MaxwellMethod) &&
        entry_method == MAXWELL3D_REG_INDEX(draw.end);
    const bool terminal_clear =
        render_follower && render_unlend_clear && back_engine != nullptr &&
        back_engine->reports_fast_draw_breaks &&
        (entry_kind == Kind::Method || entry_kind == Kind::MaxwellMethod) &&
        entry_method == MAXWELL3D_REG_INDEX(clear_surface);
    if (terminal_draw) {
        render_terminal_draw = true;
    }
    if (terminal_clear) {
        render_terminal_clear = true;
    }
    SCOPE_EXIT {
        if (terminal_draw) {
            render_terminal_draw = false;
        }
        if (terminal_clear) {
            render_terminal_clear = false;
        }
    };
    const auto note_engine_method = [this] {
        if (back_engine != nullptr && !back_engine->reports_fast_draw_breaks) {
            Nx2FastDraw::Break(Nx2FastDraw::Reason::OtherEngine);
        }
    };
    switch (static_cast<Kind>(head & 0xf)) {
    case Kind::Wrap:
        return 0;
    case Kind::Engine:
        back_engine = reinterpret_cast<Tegra::Engines::EngineInterface*>(entry[1]);
        return 2;
    case Kind::StateBlock: {
        note_engine_method();
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 count = static_cast<u32>(head >> 32);
        auto* const maxwell3d = static_cast<Tegra::Engines::Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        maxwell3d->CallStateMethodBlock(method, reinterpret_cast<const u32*>(entry + 1), count);
        return 1 + (count + 1) / 2;
    }
    case Kind::CbData: {
        note_engine_method();
        const u16 slot_mask = static_cast<u16>((head >> 16) & 0xffff);
        const u32 count = static_cast<u32>(head >> 32);
        static_cast<Tegra::Engines::Maxwell3D*>(back_engine)
            ->WriteConstBufferBlock(*system, slot_mask, reinterpret_cast<const u8*>(entry + 1),
                                    reinterpret_cast<const u32*>(entry + 3), count);
        return 3 + (count + 1) / 2;
    }
    case Kind::StateMethod: {
        note_engine_method();
        auto* const maxwell3d = static_cast<Tegra::Engines::Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        return maxwell3d->CallStateMethodRun(entry, words, true);
    }
    case Kind::Method: {
        note_engine_method();
        if ((head & RepeatMask) != 0) [[unlikely]] {
            ExecuteRepeated(head);
            return 1;
        }
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 argument = static_cast<u32>(head >> 32);
        auto* const engine = back_engine;
        if (engine->native_compute &&
            method == KEPLER_COMPUTE_REG_INDEX(data_upload) &&
            (head & (HasSegment | RepeatMask)) == 0 && (head & IsLast) != 0) {
            static constexpr bool batch_inline = true;
            if (batch_inline) {
                auto* const compute = static_cast<Tegra::Engines::KeplerCompute*>(engine);
                compute->ConsumeSink(*system);
                size_t count = 1;
                while (count < 64 && count < words &&
                       static_cast<u32>(entry[count]) == static_cast<u32>(head) &&
                       compute->CanBatchInlineData(count + 1)) {
                    ++count;
                }
                if (count > 1) {
                    Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                    std::array<u32, 64> values;
                    for (size_t i = 0; i < count; ++i) {
                        values[i] = static_cast<u32>(entry[i] >> 32);
                    }
                    compute->CallMultiMethod(*system, method, values.data(),
                                             static_cast<u32>(count), static_cast<u32>(count));
                    return count;
                }
            }
        }
        if (!engine->fast_maxwell3d) {
            if ((head & Direct) != 0) {
                static const bool method_fast = [] {
                    const char* value = Common::Switch::Get("EDEN_NX2_METHOD_FAST");
                    return value == nullptr || value[0] != '0';
                }();
                Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                if (!engine->method_sink.empty()) {
                    engine->ConsumeSink(*system);
                }
                if (method_fast && !engine->execution_mask[method]) {
                    if (engine->native_compute && (head & HasSegment) == 0) {
                        auto* const compute = static_cast<Tegra::Engines::KeplerCompute*>(engine);
                        return compute->CallStateMethodRun(entry, words);
                    }
                    engine->CallStateMethod(*system, method, argument);
                } else {
                    engine->CallMethod(*system, method, argument, true);
                }
            } else if (!engine->execution_mask[method]) {
                engine->method_sink.emplace_back(method, argument);
            } else {
                Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
                engine->ConsumeSink(*system);
                if ((head & HasSegment) != 0) {
                    engine->current_dma_segment = entry[1];
                }
                engine->CallMethod(*system, method, argument, (head & IsLast) != 0);
            }
            return (head & HasSegment) != 0 ? 2 : 1;
        }
        [[fallthrough]];
    }
    case Kind::MaxwellMethod: {
        note_engine_method();
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 argument = static_cast<u32>(head >> 32);
        auto* const engine = back_engine;
        using Tegra::Engines::Maxwell3D;
        auto* const maxwell3d = static_cast<Maxwell3D*>(engine);
        constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
        if (method - cb_data < 16 && (head & HasSegment) == 0 &&
            Nx2Perf::On(Nx2Perf::Opt::CbBatch)) {
            std::array<u32, Maxwell3D::MaxConstBufferBatch> methods;
            std::array<u32, Maxwell3D::MaxConstBufferBatch> arguments;
            methods[0] = method;
            arguments[0] = argument;
            u32 count = 1;
            while (count < methods.size() && count < words) {
                const u64 next = entry[count];
                const u32 next_method = static_cast<u32>((next >> 8) & 0xffff);
                if ((static_cast<Kind>(next & 0xf) != Kind::Method &&
                     static_cast<Kind>(next & 0xf) != Kind::MaxwellMethod) ||
                    (next & HasSegment) != 0 || next_method - cb_data >= 16) {
                    break;
                }
                methods[count] = next_method;
                arguments[count] = static_cast<u32>(next >> 32);
                ++count;
            }
            maxwell3d->ConsumeSink(*system);
            if (count == 1) {
                maxwell3d->CallMethodBackExecutable(*system, method, argument, true);
            } else {
                maxwell3d->CallConstBufferWords(*system, methods.data(), arguments.data(),
                                                count);
            }
            return count;
        }
        if (!maxwell3d->execution_mask[method] && (head & HasSegment) == 0 &&
            method < Maxwell3D::Regs::NUM_REGS && !Nx2Perf::Verify()) {
            if (!maxwell3d->method_sink.empty()) [[unlikely]] {
                maxwell3d->ConsumeSink(*system);
            }
            return maxwell3d->CallStateMethodRun(entry, words);
        }
        if ((head & Direct) != 0) {
            maxwell3d->ConsumeSink(*system);
            maxwell3d->CallMethod(*system, method, argument, true);
        } else if (!maxwell3d->execution_mask[method]) {
            maxwell3d->method_sink.emplace_back(method, argument);
        } else {
            maxwell3d->ConsumeSink(*system);
            if ((head & HasSegment) != 0) {
                maxwell3d->current_dma_segment = entry[1];
            }
            maxwell3d->CallMethod(*system, method, argument, (head & IsLast) != 0);
        }
        return (head & HasSegment) != 0 ? 2 : 1;
    }
    case Kind::Multi: {
        note_engine_method();
        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
        const u32 amount = static_cast<u32>(head >> 32);
        const size_t data = (head & HasSegment) != 0 ? 3 : 2;
        auto* const engine = back_engine;
        Nx2Profile::Scope method_scope{Nx2Profile::Zone::Method};
        engine->ConsumeSink(*system);
        if ((head & HasSegment) != 0) {
            engine->current_dma_segment = entry[2];
        }
        engine->CallMultiMethod(*system, method, reinterpret_cast<const u32*>(entry + data),
                                amount, static_cast<u32>(entry[1]));
        return data + (amount + 1) / 2;
    }
    case Kind::AddInstances: {
        using Tegra::Engines::Maxwell3D;
        const u32 count = static_cast<u32>(head >> 32);
        auto* const maxwell3d = static_cast<Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        maxwell3d->draw_manager.AddDeferredInstances(*maxwell3d, count);
        constexpr u32 draw_begin = MAXWELL3D_REG_INDEX(draw.begin);
        maxwell3d->dirty.flags[maxwell3d->dirty.tables[0][draw_begin]] = true;
        maxwell3d->dirty.flags[maxwell3d->dirty.tables[1][draw_begin]] = true;
        maxwell3d->dirty.pipeline_state_dirty |=
            maxwell3d->dirty.pipeline_state_registers[draw_begin];
        return 1;
    }
    case Kind::FinishMacro: {
        note_engine_method();
        auto* const maxwell3d = static_cast<Tegra::Engines::Maxwell3D*>(back_engine);
        maxwell3d->ConsumeSink(*system);
        maxwell3d->draw_manager.DrawDeferred(*maxwell3d);
        return 1;
    }
    case Kind::Call: {
        if ((head & FastDrawNeutral) == 0) {
            Nx2FastDraw::Break(Nx2FastDraw::Reason::Call);
        }
        const size_t payload = static_cast<size_t>((head >> 8) & 0xffffff);
        reinterpret_cast<void (*)(const u64*)>(entry[1])(entry + 2);
        return 2 + payload;
    }
    }
    return 1;
}

void GpuSplit::RunIdleHook() {
    Nx2Profile::Scope scope{Nx2Profile::Zone::BackIdleHook};
    idle_hook(idle_argument);
}

void GpuSplit::LendRenderCall(void (*call)(void*), void* argument) {
    const Nx2Profile::Scope scope{Nx2Profile::Zone::SplitWait};
    render_follower->Lend(back_entry_start, call, argument);
}

void GpuSplit::NoteBlockedEntry(u64 head) {
    for (u32 i = 0; i < blocked_entry_count; ++i) {
        if (blocked_entries[i].head == head) {
            ++blocked_entries[i].count;
            return;
        }
    }
    if (blocked_entry_count < blocked_entries.size()) {
        blocked_entries[blocked_entry_count++] = {head, 1};
    }
}

void GpuSplit::WaitRender(std::source_location) {
    if (on_back_thread && RenderPending()) {
        ++render_joins;
        const Nx2Profile::Scope scope{Nx2Profile::Zone::SplitWait};
        render_follower->Wait();
        if (two_positions) {
            RaisePlayed();
        }
    }
}

void GpuSplit::RaisePlayed() {
    if (!render_follower) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const u64 target =
        std::min(consumed.load(std::memory_order_acquire), render_follower->Floor());
    u64 current = played.load(std::memory_order_relaxed);
    while (current < target &&
           !played.compare_exchange_weak(current, target, std::memory_order_seq_cst)) {
    }
    if (current < target) {
        NotifyFront();
    }
}

bool GpuSplit::RaisePlayedAfterConsumed(u64 position) {
    if (!render_follower) {
        return false;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const u64 target = std::min(position, render_follower->Floor());
    u64 current = played.load(std::memory_order_relaxed);
    while (current < target &&
           !played.compare_exchange_weak(current, target, std::memory_order_seq_cst)) {
    }
    return current < target;
}

bool GpuSplit::CanOverlapRender(u64 entry) const {
    using Tegra::Engines::Maxwell3D;
    const auto kind = static_cast<Kind>(entry & 0xf);
    if (kind == Kind::Wrap || kind == Kind::Engine) {
        return true;
    }
    if (kind == Kind::Call && (entry & OverlapRender) != 0 &&
        (render_unlend || render_unlend_clear)) {
        return true;
    }
    if (kind == Kind::Method || kind == Kind::MaxwellMethod) {
        if (!render_unlend && !render_unlend_clear) {
            return false;
        }
        if (back_engine == nullptr || !back_engine->reports_fast_draw_breaks ||
            (entry & HasSegment) != 0) {
            return false;
        }
        const u32 method = static_cast<u32>((entry >> 8) & 0xffff);
        constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
        if (method - cb_data < 16) {
            return true;
        }
        switch (method) {
        case MAXWELL3D_REG_INDEX(draw.begin):
        case MAXWELL3D_REG_INDEX(draw.end):
        case MAXWELL3D_REG_INDEX(vertex_buffer.first):
        case MAXWELL3D_REG_INDEX(vertex_buffer.count):
        case MAXWELL3D_REG_INDEX(index_buffer.first):
        case MAXWELL3D_REG_INDEX(index_buffer.count):
        case MAXWELL3D_REG_INDEX(draw_inline_index):
        case MAXWELL3D_REG_INDEX(index_buffer32_subsequent):
        case MAXWELL3D_REG_INDEX(index_buffer16_subsequent):
        case MAXWELL3D_REG_INDEX(index_buffer8_subsequent):
        case MAXWELL3D_REG_INDEX(index_buffer32_first):
        case MAXWELL3D_REG_INDEX(index_buffer16_first):
        case MAXWELL3D_REG_INDEX(index_buffer8_first):
        case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
        case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
        case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
        case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
        case MAXWELL3D_REG_INDEX(topology_override):
        case Maxwell3D::RootTables::SelectMethod:
        case Maxwell3D::RootTables::LoadMethod:
        case MAXWELL3D_REG_INDEX(shadow_ram_control):
        case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
        case MAXWELL3D_REG_INDEX(load_mme.instruction):
        case MAXWELL3D_REG_INDEX(load_mme.start_address):
        case MAXWELL3D_REG_INDEX(falcon[4]):
        case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
        case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
        case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
        case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
        case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        case MAXWELL3D_REG_INDEX(report_semaphore.query):
        case MAXWELL3D_REG_INDEX(clear_report_value):
        case MAXWELL3D_REG_INDEX(render_enable.mode):
        case MAXWELL3D_REG_INDEX(fragment_barrier):
            return true;
        case MAXWELL3D_REG_INDEX(clear_surface):
            return render_unlend_clear;
        default:
            return false;
        }
    }
    if (kind != Kind::StateMethod && kind != Kind::StateBlock) {
        return false;
    }
    return back_engine != nullptr && back_engine->reports_fast_draw_breaks;
}
void GpuSplit::RenderLoop() {
    Common::SetCurrentThreadName("GPURender");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::SetCurrentThreadToPerformanceCores();
    if (Settings::values.pin_gpu_threads.GetValue()) {
        Common::PinCurrentThread(Common::PinnedRole::GpuRender);
    }
    system->RegisterHostThread();
    on_render_thread = true;
    u64 packets{};
    Nx2Profile::Report("GPU render thread");
    for (;;) {
        const auto kind = render_follower->PlayNext();
        if (kind == Nx2RenderFollower::Kind::Stop) {
            break;
        }
        if (two_positions) {
            RaisePlayed();
        }
        ++packets;
        Nx2Profile::Report("GPU render thread");
    }
    std::array<BlockedEntry, 16> blocked = blocked_entries;
    std::ranges::sort(blocked, [](const BlockedEntry& a, const BlockedEntry& b) {
        return a.count > b.count;
    });
    std::string blocked_text;
    for (u32 i = 0; i < blocked_entry_count; ++i) {
        if (blocked[i].count == 0) {
            break;
        }
        const u64 head = blocked[i].head;
        blocked_text += fmt::format(" kind={} method={:#x} flags={:#x}={}", head & 0xf,
                                    (head >> 8) & 0xffff, head & ~u64{0xffff00f},
                                    blocked[i].count);
    }
    LOG_INFO(HW_GPU,
             "GPU render follower: {} packets, {} overlapping entries, {} joins, {} lends; unlent "
             "draws {}, lent draws {}, unlent clear packets {}, clears lent {}; blocked entries:{}",
             packets, render_overlap_entries, render_joins, render_lends, render_unlent_draws,
             render_lent_draws, render_unlent_clears, render_lent_clears,
             blocked_text.empty() ? " none" : blocked_text);
}

void GpuSplit::BackLoop(std::stop_token stop_token) {
    using Tegra::Engines::Maxwell3D;
    Common::SetCurrentThreadName("GPUBack");
    on_back_thread = true;
    back_running.store(true, std::memory_order_release);
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    Common::SetCurrentThreadToPerformanceCores();
    Common::PinCurrentThread(Common::PinnedRole::GpuBack);
    system->RegisterHostThread();
    static constexpr bool direct_loop = true;
    static constexpr bool short_spin = true;
    const u32 spin_limit = short_spin ? 256 : 8192;
    const u64* const ring_data = ring.get();
    const char* const stats_env = Common::Switch::Get("EDEN_NX2_REPLAY_STATS");
    const bool collect_stats = stats_env != nullptr && stats_env[0] == '1';
    struct ReplayStats {
        u64 entries{};
        u64 words{};
        u64 state_runs{};
        u64 state_words{};
        u64 state_blocks{};
        u64 state_block_methods{};
        u64 cb_runs{};
        u64 cb_words{};
        std::array<u64, Maxwell3D::Regs::NUM_REGS> methods{};

        void Record(u64 head, size_t size, bool maxwell) {
            const auto kind = static_cast<Kind>(head & 0xf);
            ++entries;
            words += size;
            if (kind == Kind::StateMethod) {
                ++state_runs;
                state_words += size;
            } else if (kind == Kind::StateBlock) {
                ++state_blocks;
                state_block_methods += head >> 32;
            } else if (kind == Kind::CbData) {
                ++cb_runs;
                cb_words += head >> 32;
            } else if (maxwell && (kind == Kind::MaxwellMethod || kind == Kind::Method)) {
                const u32 method = static_cast<u32>((head >> 8) & 0xffff);
                constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
                if (method - cb_data < 16 && (head & HasSegment) == 0) {
                    ++cb_runs;
                    cb_words += size;
                }
                if (method < methods.size()) {
                    ++methods[method];
                }
            }
        }

        void Report() {
            std::string top;
            for (size_t i = 0; i < 10; ++i) {
                const auto it = std::ranges::max_element(methods);
                if (*it == 0) {
                    break;
                }
                top += fmt::format(" {:#x}={}", it - methods.begin(), *it);
                *it = 0;
            }
            LOG_INFO(HW_GPU,
                     "nx2 replay: {} entries, {} ring words; {} state runs/{} words, "
                     "{} state blocks/{} methods, {} constant-buffer runs/{} words; "
                     "most replayed Maxwell methods:{}",
                     entries, words, state_runs, state_words, state_blocks, state_block_methods,
                     cb_runs, cb_words, top);
            *this = {};
        }
    } stats;
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    u32 report_batches = 0;
    u64 read_position = 0;
    while (!stop_token.stop_requested()) {
        Nx2Profile::Report("GPU back thread");
        u64 available = published.load(std::memory_order_acquire);
        if (available == read_position) {
            Nx2Profile::Scope scope{Nx2Profile::Zone::SplitWait};
            back_idle.store(true, std::memory_order_relaxed);
            for (u32 spins = 0; spins < spin_limit && available == read_position &&
                                !hook_requested.load(std::memory_order_relaxed);
                 ++spins) {
                Pause();
                available = published.load(std::memory_order_acquire);
            }
            if (available == read_position) {
                const bool requested = hook_requested.exchange(false, std::memory_order_seq_cst);
                if (requested || !back_quiet.load(std::memory_order_relaxed)) {
                    if (idle_hook != nullptr) {
                        if (!LendsToRender() || !two_positions) {
                            WaitRender();
                        }
                        RunIdleHook();
                    }
                    back_quiet.store(true, std::memory_order_seq_cst);
                    NotifyFront();
                }
                available = published.load(std::memory_order_acquire);
            }
            if (available == read_position) {
                back_waiting.store(true, std::memory_order_seq_cst);
                for (;;) {
                    const u32 seen = wake.load(std::memory_order_seq_cst);
                    available = published.load(std::memory_order_seq_cst);
                    if (available != read_position ||
                        hook_requested.load(std::memory_order_seq_cst) ||
                        stop_token.stop_requested()) {
                        break;
                    }
                    wake.wait(seen, std::memory_order_seq_cst);
                }
                back_waiting.store(false, std::memory_order_seq_cst);
                back_idle.store(false, std::memory_order_relaxed);
                continue;
            }
            back_idle.store(false, std::memory_order_relaxed);
        }
        u64 last_store = read_position;
        back_quiet.store(false, std::memory_order_seq_cst);
        const bool plain_replay = direct_loop && !verify_repeats;
        const bool plain_profile = !Nx2Profile::Enabled() || Nx2Profile::LightProfile();
        u32 batch_entries = 0;
        while (read_position != available) {
            const size_t index = read_position & RingMask;
            back_entry_start = read_position;
            if (RenderPending()) {
                if (render_owns || CanOverlapRender(ring_data[index])) {
                    ++render_overlap_entries;
                } else {
                    NoteBlockedEntry(ring_data[index]);
                    WaitRender();
                }
            }
            const u64* const entry = ring_data + index;
            const u64 head = entry[0];
            const auto kind = static_cast<Kind>(head & 0xf);
            const size_t words =
                std::min<u64>(available - read_position, RingWords - index);
            size_t size;
            if (plain_replay && plain_profile) {
                switch (kind) {
                case Kind::Wrap:
                    size = 0;
                    break;
                case Kind::Engine:
                    back_engine =
                        reinterpret_cast<Tegra::Engines::EngineInterface*>(entry[1]);
                    size = 2;
                    break;
                case Kind::StateMethod: {
                    auto* const engine = back_engine;
                    if (engine != nullptr && engine->fast_maxwell3d) {
                        if (!engine->reports_fast_draw_breaks) {
                            Nx2FastDraw::Break(Nx2FastDraw::Reason::OtherEngine);
                        }
                        auto* const maxwell3d = static_cast<Maxwell3D*>(engine);
                        maxwell3d->ConsumeSink(*system);
                        size = maxwell3d->CallStateMethodRun(entry, words, true);
                    } else {
                        size = ExecuteImpl(entry, words);
                    }
                    break;
                }
                case Kind::StateBlock: {
                    auto* const engine = back_engine;
                    if (engine != nullptr && engine->fast_maxwell3d) {
                        if (!engine->reports_fast_draw_breaks) {
                            Nx2FastDraw::Break(Nx2FastDraw::Reason::OtherEngine);
                        }
                        const u32 method = static_cast<u32>((head >> 8) & 0xffff);
                        const u32 count = static_cast<u32>(head >> 32);
                        auto* const maxwell3d = static_cast<Maxwell3D*>(engine);
                        maxwell3d->ConsumeSink(*system);
                        maxwell3d->CallStateMethodBlock(
                            method, reinterpret_cast<const u32*>(entry + 1), count);
                        size = 1 + (count + 1) / 2;
                    } else {
                        size = ExecuteImpl(entry, words);
                    }
                    break;
                }
                default:
                    size = ExecuteImpl(entry, words);
                    break;
                }
            } else {
                Nx2Profile::Scope replay_scope{Nx2Profile::Zone::BackReplay};
                size = Execute(entry, words);
            }
            if (collect_stats) [[unlikely]] {
                const bool maxwell = (kind == Kind::MaxwellMethod || kind == Kind::Method) &&
                                     back_engine != nullptr && back_engine->fast_maxwell3d;
                stats.Record(head, size, maxwell);
            }
            read_position += size != 0 ? size : RingWords - index;
            if (hook_requested.load(std::memory_order_relaxed) &&
                idle_hook != nullptr) [[unlikely]] {
                if (!LendsToRender() || !two_positions) {
                    WaitRender();
                }
                hook_requested.store(false, std::memory_order_seq_cst);
                RunIdleHook();
            }
            if (read_position == available) {
                const u64 next_available = published.load(std::memory_order_acquire);
                if (next_available != available) {
                    SealFencedEntries(read_position);
                    consumed.store(read_position, std::memory_order_seq_cst);
                    if (two_positions) {
                        RaisePlayedAfterConsumed(read_position);
                    }
                    last_store = read_position;
                    NotifyFront();
                    available = next_available;
                }
            }
            const bool hit_wait =
                read_position >= wait_target.load(std::memory_order_relaxed);
            if ((read_position - last_store >= 4096 || hit_wait) && read_position != available) {
                if (!two_positions) {
                    WaitRender();
                }
                SealFencedEntries(read_position);
                consumed.store(read_position, std::memory_order_seq_cst);
                if (two_positions) {
                    RaisePlayedAfterConsumed(read_position);
                }
                last_store = read_position;
                NotifyFront();
            }
            if ((++batch_entries & 15) == 0 && read_position != available) {
                SealFencedEntries(read_position);
                consumed.store(read_position, std::memory_order_seq_cst);
                if (two_positions) {
                    RaisePlayedAfterConsumed(read_position);
                }
                last_store = read_position;
                NotifyFront();
            }
        }
        if (!two_positions) {
            WaitRender();
        }
        SealFencedEntries(read_position);
        consumed.store(read_position, std::memory_order_seq_cst);
        if (two_positions) {
            RaisePlayedAfterConsumed(read_position);
        }
        NotifyFront();
        if (collect_stats && (++report_batches & 0xff) == 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_report) {
                stats.Report();
                next_report = now + std::chrono::seconds{10};
            }
        }
    }
    WaitRender();
    back_running.store(false, std::memory_order_seq_cst);
    front_sleep.WakeAll();
}

}
