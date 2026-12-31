// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>

#include "common/alignment.h"
#include "common/common_types.h"

namespace Vulkan {

template <size_t NumRegions>
class StreamRing {
public:
    static constexpr size_t MaxReuseRegionLag = 4;

    StreamRing(size_t size_, size_t alignment_)
        : size{size_}, region_size{size_ / NumRegions}, alignment{alignment_} {
        region_epochs[0] = 1;
    }

    [[nodiscard]] size_t RegionSize() const noexcept {
        return region_size;
    }

    [[nodiscard]] std::pair<u64, u64> RegionEpochs(size_t offset, size_t bytes) const noexcept {
        if (bytes == 0 || offset + bytes > size) {
            return {0, 0};
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        return {region_epochs[r0], region_epochs[r1]};
    }

    [[nodiscard]] bool IsRangeReusable(size_t offset, size_t bytes, u64 epoch0,
                                       u64 epoch1) const noexcept {
        if (bytes == 0 || epoch0 == 0 || offset + bytes > size) {
            return false;
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        if (region_epochs[r0] != epoch0 || region_epochs[r1] != epoch1) {
            return false;
        }
        const size_t cur = Region(iterator);
        const size_t lag = (cur + NumRegions - r0) % NumRegions;
        return lag <= MaxReuseRegionLag;
    }

    void TouchRange(size_t offset, size_t bytes, u64 tick) noexcept {
        if (bytes == 0 || offset + bytes > size) {
            return;
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        if (sync_ticks[r0] < tick) {
            sync_ticks[r0] = tick;
        }
        if (r1 != r0 && sync_ticks[r1] < tick) {
            sync_ticks[r1] = tick;
        }
    }

    void ExtendTick(u64 from_tick, u64 to_tick) noexcept {
        if (to_tick <= from_tick) {
            return;
        }
        for (u64& t : sync_ticks) {
            if (t >= from_tick && t < to_tick) {
                t = to_tick;
            }
        }
        const size_t r_begin = Region(used_iterator);
        const size_t r_end = (std::min)(Region(iterator), NumRegions - 1);
        for (size_t r = r_begin; r <= r_end; ++r) {
            if (sync_ticks[r] < to_tick) {
                sync_ticks[r] = to_tick;
            }
        }
    }

    [[nodiscard]] std::optional<size_t> TryAllocateFast(size_t bytes) noexcept {
        const size_t end = iterator + bytes;
        if (bytes <= region_size && end < size && Region(used_iterator) == Region(iterator) &&
            Region(end) <= Region(free_iterator)) [[likely]] {
            const size_t offset = iterator;
            used_iterator = iterator;
            free_iterator = (std::max)(free_iterator, end);
            iterator = Common::AlignUp(end, alignment);
            return offset;
        }
        return std::nullopt;
    }

    template <typename IsFree>
    [[nodiscard]] std::optional<size_t> Allocate(size_t bytes, u64 tick, IsFree&& is_free) {
        if (bytes > region_size) {
            return std::nullopt;
        }
        std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + Region(iterator),
                  tick);
        used_iterator = iterator;
        const bool wraps = iterator + bytes >= size;
        if (wraps && AreRegionsActive(0, Region(bytes) + 1, is_free)) {
            return std::nullopt;
        }
        const size_t prev_free_region = Region(free_iterator);
        if (AreRegionsActive(prev_free_region + 1,
                             (std::min)(Region(iterator + bytes) + 1, NumRegions), is_free)) {
            return std::nullopt;
        }
        free_iterator = (std::max)(free_iterator, iterator + bytes);
        if (wraps) {
            std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.end(), tick);
            used_iterator = 0;
            iterator = 0;
            free_iterator = bytes;
            const size_t wrap_end = Region(bytes);
            for (size_t r = 0; r <= wrap_end; ++r) {
                ++region_epochs[r];
            }
        } else {
            const size_t new_free_region = Region(free_iterator);
            for (size_t r = prev_free_region + 1; r <= new_free_region; ++r) {
                ++region_epochs[r];
            }
        }
        const size_t offset = iterator;
        iterator = Common::AlignUp(iterator + bytes, alignment);
        return offset;
    }

    template <typename IsFree>
    [[nodiscard]] std::optional<size_t> TakeAtCursor(size_t bytes, IsFree&& is_free) {
        if (iterator + bytes >= size ||
            AreRegionsActive(Region(iterator), Region(iterator + bytes) + 1, is_free)) {
            return std::nullopt;
        }
        const size_t prev_free_region = Region(free_iterator);
        const size_t offset = iterator;
        free_iterator = (std::max)(free_iterator, offset + bytes);
        const size_t new_free_region = Region(free_iterator);
        for (size_t r = prev_free_region + 1; r <= new_free_region; ++r) {
            ++region_epochs[r];
        }
        iterator = Common::AlignUp(offset + bytes, alignment);
        return offset;
    }

private:
    [[nodiscard]] size_t Region(size_t iter) const noexcept {
        return iter / region_size;
    }

    template <typename IsFree>
    [[nodiscard]] bool AreRegionsActive(size_t region_begin, size_t region_end,
                                        IsFree& is_free) const {
        return std::any_of(sync_ticks.begin() + region_begin, sync_ticks.begin() + region_end,
                           [&is_free](u64 sync_tick) { return !is_free(sync_tick); });
    }

    size_t size;
    size_t region_size;
    size_t alignment;
    size_t iterator = 0;
    size_t used_iterator = 0;
    size_t free_iterator = 0;
    std::array<u64, NumRegions> sync_ticks{};
    std::array<u64, NumRegions> region_epochs{};
};

}
