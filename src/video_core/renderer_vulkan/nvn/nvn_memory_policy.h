// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/nvn/nvn_storage_pressure.h"

namespace Vulkan::Nvn {

struct MemoryFacts {
    u64 heap{};
    u64 budget{};
    u64 occupied{};
    u64 image_cache{};
    bool unified{};
};

struct MemoryPolicy {
    static constexpr u64 MIB = u64{1} << 20;
    static constexpr u64 LIMITED_ENTER = u64{8} << 30;
    static constexpr u64 LIMITED_LEAVE = u64{9} << 30;
    static constexpr u64 IMAGE_CACHE_MOST = 4096 * MIB;
    static constexpr u64 IMAGE_CACHE_LEAST = 2816 * MIB;
    static constexpr u64 LARGE_POOL = 64 * MIB;
    static constexpr u64 ALIAS_BATCH_MOST = 32 * MIB;
    static constexpr u64 MAX_DEMAND_POOL = 128 * MIB;
    static constexpr u64 IMPORT_HEADROOM = 768 * MIB;

    [[nodiscard]] static constexpr std::optional<u64> HostImportLimit(
        bool linux_host, bool discrete, u64 host_ram, u64 device_ram, bool switch_set) {
        if (!linux_host || !discrete || host_ram > (u64{16} << 30) || device_ram < (u64{7} << 30) ||
            switch_set) {
            return std::nullopt;
        }
        return host_ram >= (u64{14} << 30) ? 512 * MIB : 0;
    }

    [[nodiscard]] static constexpr bool Limited(u64 heap, u64 budget, bool was_limited,
                                                bool unified = false) {
        if (heap != 0 && (heap <= LIMITED_ENTER || !unified)) {
            return heap <= LIMITED_ENTER;
        }
        return budget != 0 && budget <= (was_limited ? LIMITED_LEAVE : LIMITED_ENTER);
    }

    [[nodiscard]] static constexpr u64 Reserve(u64 budget, bool limited) {
        return limited ? (std::min)(budget / 12, 512 * MIB) : 0;
    }

    [[nodiscard]] static constexpr StoragePressure Pressure(u64 budget, u64 occupied, u64 slack,
                                                            bool limited) {
        return MeasureStoragePressure(budget - Reserve(budget, limited), occupied, slack);
    }

    [[nodiscard]] static constexpr u64 Usable(u64 budget, bool limited) {
        const u64 kept = budget - Reserve(budget, limited);
        return kept - (kept * 15) / 100;
    }

    [[nodiscard]] static constexpr u64 ImageCache(const MemoryFacts& facts, bool limited) {
        const u64 percent = facts.budget <= 6144 * MIB ? 45 : 60;
        const u64 most = (std::min)(facts.budget * percent / 100, IMAGE_CACHE_MOST);
        if (!limited) {
            return most;
        }
        const u64 usable = Usable(facts.budget, limited);
        const u64 others = facts.occupied - (std::min)(facts.occupied, facts.image_cache);
        const u64 room = usable - (std::min)(usable, others);
        return (std::clamp)(room, (std::min)(most, IMAGE_CACHE_LEAST), most);
    }

    [[nodiscard]] static constexpr u64 PoolMirrors(u64 budget, u64 most, bool limited) {
        return limited && budget != 0 ? (std::min)(most, (std::max)(budget / 6, 512 * MIB)) : most;
    }

    [[nodiscard]] static constexpr bool PoolInHostMemory(const MemoryFacts& facts, u64 size,
                                                         bool limited) {
        return limited && !facts.unified && facts.budget != 0 && size >= LARGE_POOL &&
               facts.occupied + size + facts.budget / 8 > Usable(facts.budget, limited);
    }

    [[nodiscard]] static constexpr u64 RetryDelay(u32 failures) {
        return u64{1} << (std::min)(failures, 6u);
    }

    [[nodiscard]] static constexpr u64 SparsePages(u64 local_heaps, u64 budget, bool limited) {
        const u64 local =
            limited && budget != 0 ? (std::min)(local_heaps, budget) : local_heaps;
        return (std::clamp)(local / 5 * 2, u64{1} << 30, u64{12} << 30);
    }
};

class HostImportBudget {
public:
    HostImportBudget(u64 limit, u32 allocation_limit)
        : remaining{limit}, max_imports{(std::min)(1024U, allocation_limit / 4)} {}

    [[nodiscard]] bool Overlaps(u64 begin, u64 size) const {
        if (size == 0) {
            return false;
        }
        std::scoped_lock lock{mutex};
        return std::ranges::any_of(ranges, [begin, size](const auto& range) {
            const auto [base, bytes] = range;
            return begin >= base ? begin - base < bytes : base - begin < size;
        });
    }

    [[nodiscard]] u64 Remaining() const {
        std::scoped_lock lock{mutex};
        return remaining;
    }

private:
    friend class HostImportReservation;
    mutable std::mutex mutex;
    u64 remaining;
    const u32 max_imports;
    std::vector<std::pair<u64, u64>> ranges;
};

class HostImportReservation {
public:
    HostImportReservation() = default;
    HostImportReservation(const HostImportReservation&) = delete;
    HostImportReservation& operator=(const HostImportReservation&) = delete;

    ~HostImportReservation() {
        Release();
    }

    [[nodiscard]] bool TryReserve(const std::shared_ptr<HostImportBudget>& capacity, u64 address,
                                  u64 bytes, u64 available) {
        if (budget || !capacity || address == 0 || bytes == 0 ||
            bytes > MemoryPolicy::MAX_DEMAND_POOL || available < MemoryPolicy::IMPORT_HEADROOM + bytes) {
            return false;
        }
        std::scoped_lock lock{capacity->mutex};
        if (bytes > capacity->remaining || capacity->ranges.size() >= capacity->max_imports) {
            return false;
        }
        range = {address, bytes};
        capacity->ranges.push_back(range);
        capacity->remaining -= bytes;
        budget = capacity;
        return true;
    }

    void Release() {
        if (auto capacity = std::move(budget)) {
            std::scoped_lock lock{capacity->mutex};
            capacity->ranges.erase(std::ranges::find(capacity->ranges, range));
            capacity->remaining += range.second;
        }
    }

private:
    std::shared_ptr<HostImportBudget> budget;
    std::pair<u64, u64> range;
};

struct ImageCacheBudget {
    static constexpr u64 SHRINK_STEP = 128 * MemoryPolicy::MIB;
    static constexpr u64 GROW_STEP = 256 * MemoryPolicy::MIB;
    static constexpr u64 GROW_DELAY = 600;

    u64 grow_present{};
    bool started{};

    [[nodiscard]] constexpr u64 Next(u64 current, u64 wanted, u64 present, bool limited) {
        if (!started) {
            started = true;
            return wanted;
        }
        if (!limited) {
            wanted = (std::max)(wanted, current);
        }
        if (wanted < current + GROW_STEP) {
            grow_present = 0;
            return wanted + SHRINK_STEP <= current ? wanted : current;
        }
        if (grow_present == 0) {
            grow_present = present + GROW_DELAY;
        }
        if (present < grow_present) {
            return current;
        }
        grow_present = 0;
        return wanted;
    }
};

}
