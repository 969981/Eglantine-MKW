// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>

#include "common/common_types.h"

namespace Vulkan {

template <typename Attributes>
[[nodiscard]] u32 VertexBuffersRead(const Attributes& attributes, u32 loads,
                                    u32 max_bindings) noexcept {
    u32 reads{};
    for (; loads != 0; loads &= loads - 1) {
        const auto index = static_cast<std::size_t>(std::countr_zero(loads));
        if (index >= std::size(attributes)) {
            break;
        }
        const auto& attribute = attributes[index];
        if (attribute.constant == 0 && attribute.buffer < max_bindings) {
            reads |= 1U << attribute.buffer;
        }
    }
    return reads;
}

class VertexBindTracker {
public:
    void Note(u64 tick, u32 first, std::size_t count) noexcept {
        if (tick != bound_tick) {
            bound_tick = tick;
            bound_mask = 0;
        }
        const u32 last = static_cast<u32>((std::min<std::size_t>)(first + count, 32));
        for (u32 binding = first; binding < last; ++binding) {
            bound_mask |= 1U << binding;
        }
    }

    [[nodiscard]] u32 Bound(u64 tick) const noexcept {
        return tick == bound_tick ? bound_mask : 0;
    }

    [[nodiscard]] u32 Missing(u64 tick, u32 reads) const noexcept {
        return reads & ~Bound(tick);
    }

private:
    u64 bound_tick{};
    u32 bound_mask{};
};

}
