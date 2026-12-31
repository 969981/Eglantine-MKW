// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include "common/common_types.h"
#include "video_core/texture_cache/types.h"

namespace VideoCommon {

struct Nx2ListCopyStamp {
    u64 chunk{};
    bool* superseded{};
};

template <typename Handle>
struct Nx2ListPageCopy {
    Handle src;
    Handle dst;
    BufferCopy region;
    Nx2ListCopyStamp* stamp;
    bool replaces;
    bool superseded{};
};

template <typename Copy, std::size_t Extent>
u64 MarkNx2ListPageCopies(std::span<Copy, Extent> copies, u64 chunk) {
    u64 superseded = 0;
    for (auto& copy : copies) {
        if (!copy.stamp) {
            continue;
        }
        auto& stamp = *copy.stamp;
        if (copy.replaces && stamp.chunk == chunk) {
            *stamp.superseded = true;
            ++superseded;
        }
        stamp = {chunk, &copy.superseded};
    }
    return superseded;
}

}
