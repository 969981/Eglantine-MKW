// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/common_types.h"

namespace VideoCommon {

class CommandArena {
public:
    struct Header {
        u16 kind;
        u16 count;
        u32 bytes;
    };

    template <typename T>
    void Push(u16 kind, const T& body) {
        Push<T, u8>(kind, body, {});
    }

    template <typename T, typename E>
    void Push(u16 kind, const T& body, std::span<const E> array) {
        static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_copyable_v<E>);
        static_assert(alignof(T) <= Align && alignof(E) <= Align);
        ASSERT(array.size() <= 0xffff);
        const size_t array_offset = ArrayOffset<T, E>();
        const size_t bytes = Common::AlignUp(array_offset + array.size_bytes(), Align);
        const size_t start = data.size();
        data.resize(start + bytes, boost::container::default_init);
        u8* const record = data.data() + start;
        const Header header{kind, static_cast<u16>(array.size()), static_cast<u32>(bytes)};
        std::memcpy(record, &header, sizeof(header));
        std::memcpy(record + sizeof(Header), &body, sizeof(T));
        if (!array.empty()) {
            std::memcpy(record + array_offset, array.data(), array.size_bytes());
        }
        ++records;
    }

    template <typename Visit>
    void ForEach(Visit&& visit) const {
        for (size_t offset = 0; offset < data.size();) {
            const u8* const record = data.data() + offset;
            Header header;
            std::memcpy(&header, record, sizeof(header));
            visit(header.kind, record);
            offset += header.bytes;
        }
    }

    template <typename T>
    [[nodiscard]] static T Body(const u8* record) {
        T body;
        std::memcpy(&body, record + sizeof(Header), sizeof(T));
        return body;
    }

    template <typename T, typename E>
    [[nodiscard]] static std::span<const E> Array(const u8* record) {
        Header header;
        std::memcpy(&header, record, sizeof(header));
        return {reinterpret_cast<const E*>(record + ArrayOffset<T, E>()), header.count};
    }

    [[nodiscard]] bool Empty() const noexcept {
        return data.empty() && write_wait == 0;
    }

    void WaitForWrite(u64 stamp) noexcept {
        write_wait = (std::max)(write_wait, stamp);
    }

    [[nodiscard]] u64 WriteWait() const noexcept {
        return write_wait;
    }

    [[nodiscard]] u64 TakeWriteWait() noexcept {
        return std::exchange(write_wait, 0);
    }

    [[nodiscard]] size_t Records() const noexcept {
        return records;
    }

    [[nodiscard]] size_t Bytes() const noexcept {
        return data.size();
    }

    void Clear() noexcept {
        data.clear();
        records = 0;
        write_wait = 0;
    }

    void Swap(CommandArena& other) noexcept {
        data.swap(other.data);
        std::swap(records, other.records);
        std::swap(write_wait, other.write_wait);
    }

private:
    static constexpr size_t Align = 8;

    template <typename T, typename E>
    static constexpr size_t ArrayOffset() {
        return Common::AlignUp(sizeof(Header) + sizeof(T), alignof(E));
    }

    boost::container::small_vector<u8, 256> data;
    size_t records{};
    u64 write_wait{};
};

class ArenaClock {
public:
    static constexpr u64 Window = 4096;
    static constexpr u64 EdgeWindow = 4096;

    [[nodiscard]] u64 Now() const noexcept {
        return next.load(std::memory_order_acquire);
    }

    u64 Close() noexcept {
        const u64 stamp = next.load(std::memory_order_relaxed);
        next.store(stamp + 1, std::memory_order_release);
        return stamp;
    }

    void Map(u64 stamp, u64 tick) noexcept {
        if (tick < max_tick) [[unlikely]] {
            tick = max_tick;
        }
        max_tick = tick;
        ticks[stamp % Window].store(tick, std::memory_order_relaxed);
        if (stamp == edge_max_stamp + 1 && stamp != 0) [[likely]] {
            edge_max_stamp = stamp;
            if (tick != last_edge_tick) {
                AddEdge(stamp, tick);
            }
        } else {
            MapOffOrder(stamp, tick);
        }
        mapped.store(stamp, std::memory_order_release);
    }

    void Map(u64 tick) noexcept {
        const u64 stamp = next.load(std::memory_order_relaxed);
        Map(stamp, tick);
        next.store(stamp + 1, std::memory_order_release);
    }

    template <typename TickDone>
    [[nodiscard]] bool IsFree(u64 stamp, TickDone&& tick_done) const {
        const std::optional<u64> tick = TickOf(stamp);
        return tick && tick_done(*tick);
    }

    [[nodiscard]] u64 OutOfOrderMaps() const noexcept {
        return out_of_order_maps.load(std::memory_order_relaxed);
    }

    [[nodiscard]] u64 Mapped() const noexcept {
        return mapped.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 TickAt(u64 stamp, u64 last_mapped) const noexcept {
        if (last_mapped - stamp > Window - 2) {
            return OldTick(stamp, last_mapped);
        }
        return ticks[stamp % Window].load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::optional<u64> TickOf(u64 stamp) const {
        const u64 last = mapped.load(std::memory_order_acquire);
        if (stamp > last) {
            return std::nullopt;
        }
        if (last - stamp > Window - 2) {
            return OldTick(stamp, last);
        }
        return ticks[stamp % Window].load(std::memory_order_relaxed);
    }

private:
    static constexpr u64 NoEdgeTick = ~u64{0};

    void AddEdge(u64 stamp, u64 tick) noexcept {
        const u64 edge = edges.load(std::memory_order_relaxed);
        edge_stamps[edge % EdgeWindow].store(stamp, std::memory_order_release);
        edge_ticks[edge % EdgeWindow].store(tick, std::memory_order_release);
        edges.store(edge + 1, std::memory_order_release);
        last_edge_tick = tick;
    }

    YUZU_NO_INLINE void MapOffOrder(u64 stamp, u64 tick) noexcept {
        if (stamp <= edge_max_stamp) {
            out_of_order_maps.store(out_of_order_maps.load(std::memory_order_relaxed) + 1,
                                    std::memory_order_relaxed);
            RaiseSlots(0, Window, tick);
            edge_floor.store(edges.load(std::memory_order_relaxed), std::memory_order_release);
            last_edge_tick = NoEdgeTick;
            return;
        }
        const u64 first = edge_max_stamp + 1;
        const u64 skipped = (std::min)(stamp - first, Window - 1);
        RaiseSlots(stamp - skipped, skipped, tick);
        edge_max_stamp = stamp;
        if (tick != last_edge_tick) {
            AddEdge(first, tick);
        }
    }

    void RaiseSlots(u64 first, u64 count, u64 tick) noexcept {
        for (u64 stamp = first; stamp < first + count; ++stamp) {
            auto& slot = ticks[stamp % Window];
            if (slot.load(std::memory_order_relaxed) < tick) {
                slot.store(tick, std::memory_order_relaxed);
            }
        }
    }

    static constexpr u64 EdgeSlack = 64;

    [[nodiscard]] YUZU_NO_INLINE u64 OldTick(u64 stamp, u64 last) const noexcept {
        const u64 bound = ticks[(last - (Window - 2)) % Window].load(std::memory_order_relaxed);
        const u64 count = edges.load(std::memory_order_acquire);
        const u64 kept_from = edge_floor.load(std::memory_order_acquire);
        const u64 depth = EdgeWindow - EdgeSlack;
        const u64 first = (std::max)(count > depth ? count - depth : 0, kept_from);
        u64 lo = first;
        u64 hi = count;
        if (lo >= hi || edge_stamps[lo % EdgeWindow].load(std::memory_order_acquire) > stamp) {
            return bound;
        }
        while (hi - lo > 1) {
            const u64 mid = lo + (hi - lo) / 2;
            if (edge_stamps[mid % EdgeWindow].load(std::memory_order_acquire) <= stamp) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        const u64 tick = edge_ticks[lo % EdgeWindow].load(std::memory_order_acquire);
        if (edges.load(std::memory_order_acquire) >= first + EdgeWindow ||
            edge_floor.load(std::memory_order_acquire) != kept_from) {
            return bound;
        }
        return (std::min)(bound, tick);
    }

    alignas(64) std::atomic<u64> next{1};
    alignas(64) std::atomic<u64> mapped{};
    alignas(64) u64 last_edge_tick{NoEdgeTick};
    u64 edge_max_stamp{};
    u64 max_tick{};
    std::atomic<u64> out_of_order_maps{};
    alignas(64) std::array<std::atomic<u64>, Window> ticks{};
    alignas(64) std::atomic<u64> edges{};
    std::atomic<u64> edge_floor{};
    std::array<std::atomic<u64>, EdgeWindow> edge_stamps{};
    std::array<std::atomic<u64>, EdgeWindow> edge_ticks{};
};

}
