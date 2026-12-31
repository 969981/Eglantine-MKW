// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/buffer_cache/readback_batch.h"

namespace {

struct Entry {
    u32 buffer_id;
    u32 order;
};

}

TEST_CASE("Readback batching groups by buffer and keeps within-buffer order", "[readback_batch]") {
    std::vector<Entry> entries{{2, 0}, {1, 1}, {2, 2}, {1, 3}, {3, 4}, {1, 5}};
    std::vector<std::pair<u32, std::vector<u32>>> batches;
    VideoCommon::ForEachReadbackBatch(std::span{entries}, &Entry::buffer_id,
                                      [&](u32 buffer_id, std::span<Entry> batch) {
        std::vector<u32> orders;
        for (const Entry& entry : batch) {
            orders.push_back(entry.order);
        }
        batches.emplace_back(buffer_id, std::move(orders));
    });

    const std::vector<std::pair<u32, std::vector<u32>>> expected{
        {1, {1, 3, 5}},
        {2, {0, 2}},
        {3, {4}},
    };
    CHECK(batches == expected);
}

TEST_CASE("Readback batching accepts empty and single-buffer input", "[readback_batch]") {
    std::vector<Entry> empty;
    int calls = 0;
    VideoCommon::ForEachReadbackBatch(std::span{empty}, &Entry::buffer_id,
                                      [&](u32, std::span<Entry>) { ++calls; });
    CHECK(calls == 0);

    std::vector<Entry> single{{7, 0}, {7, 1}, {7, 2}};
    std::vector<u32> orders;
    VideoCommon::ForEachReadbackBatch(std::span{single}, &Entry::buffer_id,
                                      [&](u32 buffer_id, std::span<Entry> batch) {
        CHECK(buffer_id == 7);
        CHECK(calls == 0);
        ++calls;
        for (const Entry& entry : batch) {
            orders.push_back(entry.order);
        }
    });
    CHECK(calls == 1);
    const std::vector<u32> expected{0, 1, 2};
    CHECK(orders == expected);
}
