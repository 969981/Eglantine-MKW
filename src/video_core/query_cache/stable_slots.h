// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <utility>

#include "common/assert.h"

namespace VideoCommon {

template <typename T, std::size_t FirstSegment = 256>
class StableSlots {
    static_assert(std::has_single_bit(FirstSegment), "FirstSegment must be a power of two");

public:
    StableSlots() = default;

    ~StableSlots() {
        const std::size_t count_now = count.load(std::memory_order_relaxed);
        for (std::size_t index = 0; index < count_now; ++index) {
            std::destroy_at(Find(index));
        }
        for (std::size_t segment = 0; segment < Segments; ++segment) {
            if (T* const base = segments[segment].load(std::memory_order_relaxed)) {
                ::operator delete(base, std::align_val_t{alignof(T)});
            }
        }
    }

    StableSlots(const StableSlots&) = delete;
    StableSlots& operator=(const StableSlots&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return count.load(std::memory_order_relaxed);
    }

    template <typename... Args>
    T& emplace_back(Args&&... args) {
        const std::size_t index = count.load(std::memory_order_relaxed);
        const auto [segment, offset] = Locate(index);
        T* base = segments[segment].load(std::memory_order_relaxed);
        if (base == nullptr) {
            base = static_cast<T*>(::operator new(sizeof(T) * (FirstSegment << segment),
                                                  std::align_val_t{alignof(T)}));
            segments[segment].store(base, std::memory_order_relaxed);
        }
        T* const element = std::construct_at(base + offset, std::forward<Args>(args)...);
        count.store(index + 1, std::memory_order_relaxed);
        return *element;
    }

    T& operator[](std::size_t index) noexcept {
        return *Find(index);
    }

    const T& operator[](std::size_t index) const noexcept {
        return *Find(index);
    }

private:
    static constexpr std::size_t Segments =
        std::numeric_limits<std::size_t>::digits - std::countr_zero(FirstSegment);

    static constexpr std::pair<std::size_t, std::size_t> Locate(std::size_t index) noexcept {
        const std::size_t segment = std::bit_width(index / FirstSegment + 1) - 1;
        return {segment, index - FirstSegment * ((std::size_t{1} << segment) - 1)};
    }

    T* Find(std::size_t index) const noexcept {
        const auto [segment, offset] = Locate(index);
        DEBUG_ASSERT(segment < Segments);
        return std::launder(segments[segment].load(std::memory_order_relaxed) + offset);
    }

    std::array<std::atomic<T*>, Segments> segments{};
    std::atomic<std::size_t> count{};
};

}
