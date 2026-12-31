// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "video_core/nx2_perf.h"

namespace VideoCommon::GpuTrace {
struct StateAccess;
}

namespace Tegra {

inline std::uint32_t ReduceSemaphore(std::uint32_t op, bool is_signed, std::uint32_t value,
                                     std::uint32_t payload) {
    switch (op) {
    case 0: return value + payload;
    case 1: return is_signed ? std::uint32_t((std::min)(std::int32_t(value), std::int32_t(payload)))
                             : (std::min)(value, payload);
    case 2: return is_signed ? std::uint32_t((std::max)(std::int32_t(value), std::int32_t(payload)))
                             : (std::max)(value, payload);
    case 3: return value >= payload ? 0 : value + 1;
    case 4: return value == 0 || value > payload ? payload : value - 1;
    case 5: return value & payload;
    case 6: return value | payload;
    default: return value ^ payload;
    }
}

class NativeQmdScheduler {
    friend struct ::VideoCommon::GpuTrace::StateAccess;

public:
    using Word = std::uint32_t;
    using Address = std::uint64_t;
    using Descriptor = std::array<Word, 64>;

    static bool PublishesCompletion(const Descriptor& qmd) {
        for (const auto base : ReleaseSlots) {
            if (qmd[base + 1] & (1U << 23)) {
                return true;
            }
        }
        return (qmd[16] & 1U) != 0;
    }

    struct RejectShaderDispatch { bool operator()(const Descriptor&) const { return false; } };

    bool nx2_perf = VideoCommon::Nx2Perf::On(VideoCommon::Nx2Perf::Opt::QmdScratch);

    struct OwnTable {};
    NativeQmdScheduler() = default;
    explicit NativeQmdScheduler(OwnTable) : table{&own_states} {}
    NativeQmdScheduler(const NativeQmdScheduler&) = delete;
    NativeQmdScheduler& operator=(const NativeQmdScheduler&) = delete;

    void CopyStates(const NativeQmdScheduler& other) {
        if (table != other.table) {
            *table = *other.table;
        }
    }
    [[nodiscard]] bool SameStates(const NativeQmdScheduler& other) const {
        return *table == *other.table;
    }
    [[nodiscard]] std::size_t StateCount() const {
        return table->size();
    }
    void Clear() {
        table->clear();
        undo.clear();
        attempting = false;
    }
    static void ClearSharedStates() {
        shared_states.clear();
        restored_nonempty.store(false, std::memory_order_release);
        state_epoch.fetch_add(1, std::memory_order_release);
    }

    void BeginAttempt() {
        undo.clear();
        attempting = true;
    }
    void CommitAttempt() {
        undo.clear();
        attempting = false;
    }
    void RollbackAttempt() {
        auto& states = *table;

        for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
            if (it->second) {
                states.insert_or_assign(it->first, *it->second);
            } else {
                states.erase(it->first);
            }
        }
        undo.clear();
        attempting = false;
    }

    std::function<void(std::string_view, Address, std::int32_t)> trace;

    std::function<void(Address, std::size_t, std::span<const Word, 4>)> skipped_release;

    static bool IsDecodableRelease(Word flags) {
        const Word size = flags >> 30;
        if (flags & (1U << 29)) return false;
        if (flags & (1U << 26)) return size == 1 && ((flags >> 24) & 3) < 2;
        return size <= 1;
    }
    template <typename Read, typename Release>
    std::string_view Signal(Address address, Word argument, Read read, Release release) {
        return Signal(address, argument, read, release, RejectShaderDispatch{});
    }
    template <typename Read, typename Release, typename Dispatch>
    std::string_view Signal(Address address, Word argument, Read read, Release release, Dispatch dispatch) {
        struct Pending { Address address; Word action; Word count; };
        auto& states = *table;

        Descriptor descriptor{};
        std::string_view error;
        std::array<Pending, 256> pending;
        if (!nx2_perf || VideoCommon::Nx2Perf::Verify()) pending = {};
        std::size_t count = 1;
        pending[0] = {address, argument & 15, ((argument >> 14) & 0x3ff) + 1};
        for (std::size_t i = 0; i < count; ++i) {
            const auto request = pending[i];
            if (states.size() >= 4096 && !states.contains(request.address)) {

                if (attempting) {
                    for (const auto& [kept_address, kept] : states) {
                        if (kept.completed && kept.deferred == 0) {
                            undo.emplace_back(kept_address, kept);
                        }
                    }
                }
                std::erase_if(states, [](const auto& entry) {
                    return entry.second.completed && entry.second.deferred == 0;
                });
                if (states.size() >= 4096) return "QMD cache limit";
            }
            if (attempting) {
                const auto found = states.find(request.address);
                undo.emplace_back(request.address, found != states.end()
                                                       ? std::optional<State>{found->second}
                                                       : std::nullopt);
            }
            auto& state = states[request.address];
            bool just_loaded = false;
            if (request.action == 3 || request.action == 2) {
                if (request.action == 3 || !state.loaded) {
                    if (!read(request.address, descriptor))
                        return "unmapped QMD";
                    just_loaded = true;
                    const auto& qmd = descriptor;
                    if ((qmd[18] & 0xff) != 0x30 || (qmd[4] & 0x100)) return "unsupported QMD version or queue";
                    if constexpr (std::is_same_v<Dispatch, RejectShaderDispatch>) {
                        if (qmd[12] && (qmd[13] & 0xffff) && (qmd[14] & 0xffff))
                            return "native shader dispatch required";
                    }
                    state.dependencies = std::int32_t((qmd[4] >> 14) & 0xffff) + state.deferred;
                    if (trace) trace("base", request.address, std::int32_t((qmd[4] >> 14) & 0xffff));
                    if (trace) trace("load", request.address, state.dependencies);
                    state.deferred = 0;
                    state.loaded = true;
                    state.completed = false;
                }
                state.scheduled = true;
            } else if (request.action == 7 || request.action == 12) {
                const auto delta = request.action == 7 ? -std::int32_t(request.count) : std::int32_t(request.count);
                if (!state.loaded || state.completed) {
                    state.deferred += delta;
                    if (trace) trace("defer", request.address, state.deferred);
                    continue;
                }
                state.dependencies += delta;
                if (trace) trace("count", request.address, state.dependencies);
            } else if (request.action == 0 || request.action == 1) {
                continue;
            } else {
                return "unsupported PCAS action";
            }
            if (!state.loaded || !state.scheduled || state.completed || state.dependencies > 0) continue;
            if (state.dependencies < 0) return "QMD dependency underflow";

            if (!just_loaded && !read(request.address, descriptor))
                return "unmapped QMD";
            const auto qmd = descriptor;
            if ((qmd[18] & 0xff) != 0x30 || (qmd[4] & 0x100)) return "unsupported QMD version or queue";

            const bool dispatched = !(qmd[12] && (qmd[13] & 0xffff) && (qmd[14] & 0xffff)) || dispatch(qmd);
            if (!dispatched) error = "native shader dispatch required";
            if (trace) trace("run", request.address, dispatched ? 1 : 0);
            state.completed = true;
            for (std::size_t slot = 0; slot < ReleaseSlots.size(); ++slot) {
                const Word base = ReleaseSlots[slot];
                const Word flags = qmd[base + 1];
                if (!(flags & (1U << 23))) continue;

                if (!IsDecodableRelease(flags)) {
                    if (skipped_release) skipped_release(request.address, slot, std::span<const Word, 4>{&qmd[base], 4});
                    if (error.empty()) error = "unsupported QMD release format";
                    continue;
                }
                const Address destination = (Address{flags & 0xff} << 32) | qmd[base];
                if (!release(destination, qmd[base + 2], flags)) return "unmapped QMD release";
            }
            if (qmd[16] & 1) {
                const Word action = (qmd[16] >> 1) & 7;
                if (action != 4 && action != 3 && action != 1) return "unsupported dependent QMD action";
                if (count == pending.size()) return "QMD chain limit";
                pending[count++] = {Address{qmd[15]} << 8, action == 4 ? 7U : action == 3 ? 3U : 2U, 1};
            }
            if (qmd[16] & (1U << 5)) return "second dependent QMD unsupported";
        }
        return error;
    }

    struct SavedState {
        Address address;
        Descriptor descriptor;
        std::int32_t dependencies;
        std::int32_t deferred;
        std::uint8_t loaded;
        std::uint8_t scheduled;
        std::uint8_t completed;
        std::uint8_t reserved[5];
    };
    static u64 StateEpoch() noexcept {
        return state_epoch.load(std::memory_order_acquire);
    }
    static bool RestoredMirrorUnknown() noexcept {
        return restored_nonempty.load(std::memory_order_acquire);
    }
    static std::vector<SavedState> SnapshotStates() {
        std::vector<SavedState> out;
        out.reserve(shared_states.size());
        for (const auto& [address, state] : shared_states) {
            out.push_back({address, Descriptor{}, state.dependencies, state.deferred,
                           std::uint8_t(state.loaded), std::uint8_t(state.scheduled),
                           std::uint8_t(state.completed), {}});
        }
        return out;
    }
    static void RestoreStates(const std::vector<SavedState>& saved) {
        shared_states.clear();
        bool relevant = false;
        for (const auto& s : saved) {
            shared_states[s.address] = {s.dependencies, s.deferred, s.loaded != 0,
                                        s.scheduled != 0, s.completed != 0};
            relevant |= s.loaded != 0 || s.scheduled != 0 || s.completed != 0 ||
                        s.deferred != 0 || s.dependencies != 0;
        }
        restored_nonempty.store(relevant, std::memory_order_release);
        state_epoch.fetch_add(1, std::memory_order_release);
    }
    static std::size_t PendingStates(const std::vector<SavedState>& saved) {
        return std::size_t(std::count_if(saved.begin(), saved.end(), [](const SavedState& s) {
            return (s.scheduled && !s.completed) || s.deferred != 0;
        }));
    }
private:

    static constexpr std::array<Word, 3> ReleaseSlots{24, 28, 52};

    struct State {
        std::int32_t dependencies{};
        std::int32_t deferred{};
        bool loaded{};
        bool scheduled{};
        bool completed{};
        bool operator==(const State&) const = default;
    };

    static inline std::atomic<u64> state_epoch{0};
    static inline std::atomic<bool> restored_nonempty{false};
    static inline std::unordered_map<Address, State> shared_states;
    std::unordered_map<Address, State> own_states;
    std::unordered_map<Address, State>* table{&shared_states};

    bool attempting{};
    std::vector<std::pair<Address, std::optional<State>>> undo;
};
}
