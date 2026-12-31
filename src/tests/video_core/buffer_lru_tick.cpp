// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/buffer_base.h"

TEST_CASE("Buffer LRU touch tick starts unset and records frame ticks",
          "[video_core][buffer_cache]") {
    VideoCommon::BufferBase buffer(0x10000, 0x1000);
    REQUIRE(buffer.getLruTick() == ~u64{0});
    buffer.setLruTick(4);
    REQUIRE(buffer.getLruTick() == 4);
    buffer.setLruTick(4);
    REQUIRE(buffer.getLruTick() == 4);
    buffer.setLruTick(5);
    REQUIRE(buffer.getLruTick() == 5);
    VideoCommon::BufferBase moved{std::move(buffer)};
    REQUIRE(moved.getLruTick() == 5);
}
