// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/sparse_large_vector.h"

namespace {

using Entry = Common::PageTable::PageEntryData;

}

TEST_CASE("Page table block ids do not wrap", "[common]") {
    REQUIRE(Entry::BlockIdForMapping(0) == 0);
    REQUIRE(Entry::BlockIdForMapping(65534) == 65534);
    REQUIRE(Entry::BlockIdForMapping(65535) == Entry::INVALID_BLOCK_ID);
    REQUIRE(Entry::BlockIdForMapping(65536) == Entry::INVALID_BLOCK_ID);
    REQUIRE(Entry::BlockIdForMapping((std::numeric_limits<u64>::max)()) ==
            Entry::INVALID_BLOCK_ID);
}

TEST_CASE("Page table fast spans reject exhausted block ids", "[common]") {
    REQUIRE(Entry::CanFastSpan(7, 7));
    REQUIRE_FALSE(Entry::CanFastSpan(7, 8));
    REQUIRE_FALSE(Entry::CanFastSpan(Entry::INVALID_BLOCK_ID, Entry::INVALID_BLOCK_ID));
}

TEST_CASE("SparseLargeVector uses a consistent host page layout", "[common][sparse_page]") {
    const auto check = [](Common::HostPageLayout page) {
        REQUIRE(std::has_single_bit(page.size));
        REQUIRE(page.shift == std::countr_zero(page.size));
        REQUIRE((page.mask & (page.size * 3 - 1)) == page.size * 2);
        REQUIRE((page.mask & (page.size * 3)) == page.size * 3);
    };
    check(Common::HostPage);
    check({4096});
    check({16384});
    check({65536});
}

TEST_CASE("SparseLargeVector zeroes every entry of a region", "[common]") {
    const std::size_t entries_per_page = Common::HostPage.size / sizeof(Entry);
    Common::SparseLargeVector<Entry> entries(entries_per_page * 4);
    const std::size_t begin = entries_per_page / 2;
    const std::size_t end = entries_per_page * 3 + entries_per_page / 2;

    entries.CommitRegion(0, entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries.GetUnchecked(i).Store(false, Common::PageType::Memory, 1, 0x1000);
    }

    entries.ZeroRegion(begin, end);

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const bool zeroed = i >= begin && i < end;
        REQUIRE((entries[i].Type() == Common::PageType::Unmapped) == zeroed);
    }
}

TEST_CASE("SparseLargeVector keeps zeroed pages writable for in-flight stores", "[common]") {
    const std::size_t entries_per_page = Common::HostPage.size / sizeof(Entry);
    Common::SparseLargeVector<Entry> entries(entries_per_page * 2);
    const std::size_t index = entries_per_page + 3;

    entries.CommitRegion(index, index + 1);
    Entry& entry = entries.GetUnchecked(index);
    entry.Store(false, Common::PageType::RasterizerCachedMemory, 1, 0x1000);

    entries.ZeroRegion(entries_per_page, entries_per_page * 2);
    REQUIRE(entries[index].Type() == Common::PageType::Unmapped);

    entry.Store(false, Common::PageType::Memory, 1, 0x1000);
    REQUIRE(entries[index].Type() == Common::PageType::Memory);

    entries.ZeroRegion(entries_per_page, entries_per_page * 2);
    REQUIRE(entries[index].Type() == Common::PageType::Unmapped);
}
