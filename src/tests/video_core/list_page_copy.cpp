// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/list_page_copy.h"

namespace {
using Copy = VideoCommon::Nx2ListPageCopy<u64>;

Copy MakeCopy(VideoCommon::Nx2ListCopyStamp* stamp, bool replaces) {
    return Copy{
        .src = 1,
        .dst = 2,
        .region = {.src_offset = 0, .dst_offset = 0, .size = 64},
        .stamp = stamp,
        .replaces = replaces,
    };
}
}

TEST_CASE("Unpublished list page copies supersede earlier copies in the same chunk",
          "[list_page_copy]") {
    VideoCommon::Nx2ListCopyStamp stamp;
    std::array first_batch{MakeCopy(&stamp, false)};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{first_batch}, 7) == 0);
    CHECK_FALSE(first_batch[0].superseded);
    CHECK(stamp.chunk == 7);
    CHECK(stamp.superseded == &first_batch[0].superseded);

    std::array covered_batch{MakeCopy(&stamp, true)};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{covered_batch}, 7) == 1);
    CHECK(first_batch[0].superseded);
    CHECK_FALSE(covered_batch[0].superseded);
    CHECK(stamp.chunk == 7);
    CHECK(stamp.superseded == &covered_batch[0].superseded);

    std::array partial_batch{MakeCopy(&stamp, false)};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{partial_batch}, 7) == 0);
    CHECK_FALSE(covered_batch[0].superseded);
    CHECK(stamp.superseded == &partial_batch[0].superseded);

    std::array next_chunk{MakeCopy(&stamp, true)};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{next_chunk}, 8) == 0);
    CHECK_FALSE(partial_batch[0].superseded);
    CHECK_FALSE(next_chunk[0].superseded);
    CHECK(stamp.chunk == 8);
    CHECK(stamp.superseded == &next_chunk[0].superseded);
}

TEST_CASE("Unpublished list page copies update stamps after a vector move", "[list_page_copy]") {
    VideoCommon::Nx2ListCopyStamp stamp;
    std::vector<Copy> batch{MakeCopy(&stamp, false)};
    const Copy* const address = batch.data();
    std::vector<Copy> moved = std::move(batch);
    batch.clear();
    std::span records{moved};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(records, 3) == 0);
    CHECK(moved.data() == address);
    CHECK(stamp.superseded == &moved[0].superseded);

    std::vector<Copy> replacement{MakeCopy(&stamp, true)};
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{replacement}, 3) == 1);
    CHECK(moved[0].superseded);
}

TEST_CASE("Unpublished list page copies without state still stamp their batch", "[list_page_copy]") {
    std::array copies{MakeCopy(nullptr, true), MakeCopy(nullptr, false)};
    std::array<VideoCommon::Nx2ListCopyStamp, 1> stamp;
    copies[1].stamp = &stamp[0];
    REQUIRE(VideoCommon::MarkNx2ListPageCopies(std::span{copies}, 4) == 0);
    CHECK(stamp[0].chunk == 4);
    CHECK(stamp[0].superseded == &copies[1].superseded);
}
