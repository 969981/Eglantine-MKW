// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>

namespace VideoCommon {

template <typename Download, typename BufferId, typename Visit>
void ForEachReadbackBatch(std::span<Download> downloads, BufferId Download::*buffer_id,
                          Visit&& visit) {
    std::ranges::stable_sort(downloads, {}, buffer_id);
    std::size_t begin = 0;
    while (begin < downloads.size()) {
        const BufferId id = downloads[begin].*buffer_id;
        std::size_t end = begin + 1;
        while (end < downloads.size() && downloads[end].*buffer_id == id) {
            ++end;
        }
        visit(id, downloads.subspan(begin, end - begin));
        begin = end;
    }
}

}
