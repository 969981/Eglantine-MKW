// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/container/unordered_map.h"

namespace Vulkan {

template <typename Entry, typename Allocator = std::allocator<Entry>>
struct StagingBufferEntries {
    bool RetireDeferred(u64 index, u64 tick) noexcept {
        static_assert(std::is_nothrow_move_constructible_v<Entry>);
        const auto entry = deferred.find(index);
        if (entry == deferred.end()) {
            return false;
        }
        entry->second.tick = tick;
        entries.push_back(std::move(entry->second));
        deferred.erase(entry);
        return true;
    }

    std::vector<Entry, Allocator> entries;
    Common::unordered_map<u64, Entry> deferred{};
    size_t delete_index{};
    size_t iterate_index{};
};

}
