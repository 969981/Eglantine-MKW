// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/front_qmd.h"
#include "video_core/gpu_split.h"
#include "video_core/native_qmd.h"

using Tegra::NativeQmdScheduler;
using Address = NativeQmdScheduler::Address;
using Descriptor = NativeQmdScheduler::Descriptor;
using Word = NativeQmdScheduler::Word;

namespace {

constexpr Word Enable = 1U << 23;
constexpr Word OneWord = 1U << 30;
constexpr Word Reduction = 1U << 26;

struct Released {
    Address address;
    Word payload;
    Word flags;
    bool operator==(const Released&) const = default;
};

Descriptor MakeQmd() {
    Descriptor qmd{};
    qmd[18] = 0x30;
    return qmd;
}

void SetRelease(Descriptor& qmd, Word base, Word address, Word flags, Word payload) {
    qmd[base] = address;
    qmd[base + 1] = flags;
    qmd[base + 2] = payload;
}

struct AliasedMemory {
    std::map<Address, Address> pages;
    std::map<Address, std::array<std::uint8_t, 0x1000>> device;

    [[nodiscard]] std::optional<std::uint64_t> Device(Address address) const {
        const auto it = pages.find(address & ~Address{0xfff});
        if (it == pages.end()) {
            return std::nullopt;
        }
        return it->second + (address & 0xfff);
    }
    [[nodiscard]] bool IsMapped(Address address, std::uint64_t size) const {
        for (Address page = address & ~Address{0xfff}; page < address + size; page += 0x1000) {
            if (!pages.contains(page)) {
                return false;
            }
        }
        return true;
    }
    void Read(Address address, void* data, std::uint64_t size) const {
        const Address at = *Device(address);
        std::memcpy(data, device.at(at & ~Address{0xfff}).data() + (at & 0xfff), size);
    }
    [[nodiscard]] Word ReadWord(Address address) const {
        Word word;
        Read(address, &word, sizeof(word));
        return word;
    }
    [[nodiscard]] bool InSyncpointShim(Address, std::uint64_t) const {
        return false;
    }
    [[nodiscard]] bool GpuWritten(std::uint64_t, std::uint64_t) const {
        return false;
    }
    [[nodiscard]] std::uint64_t WritesTarget(const VideoCommon::GpuSplit&, Address,
                                             std::uint64_t) const {
        return 0;
    }
    void NoteWrite(VideoCommon::GpuSplit&, Address, std::uint64_t) const {}
    void NoteWriteAt(VideoCommon::GpuSplit&, Address, std::uint64_t, std::uint64_t) const {}
    [[nodiscard]] std::uint64_t OtherWritesTarget(const VideoCommon::GpuSplit&, Address) const {
        return 0;
    }
    void NoteSemaphoreRelease(VideoCommon::GpuSplit&, Address, u64 = sizeof(u32)) const {}
    [[nodiscard]] const void* Id() const {
        return this;
    }

    void Store(Address address, const Descriptor& qmd) {
        const Address at = *Device(address);
        std::memcpy(device[at & ~Address{0xfff}].data() + (at & 0xfff), qmd.data(), sizeof(qmd));
    }
};

}

TEST_CASE("A QMD scheduler with a table of its own schedules apart from the shared one",
          "[video_core][native_qmd]") {
    constexpr Address address = 0x40000;
    auto qmd = MakeQmd();
    qmd[4] = 1U << 14;
    SetRelease(qmd, 24, 0x5000, Enable | OneWord, 1);
    const std::map<Address, Descriptor> memory{{address, qmd}};
    const auto signal = [&](NativeQmdScheduler& scheduler, Word action) {
        std::vector<Released> released;
        const auto error = scheduler.Signal(
            address, action,
            [&](Address qmd_address, Descriptor& descriptor) {
                const auto it = memory.find(qmd_address);
                if (it == memory.end()) {
                    return false;
                }
                descriptor = it->second;
                return true;
            },
            [&](Address destination, Word payload, Word flags) {
                released.push_back({destination, payload, flags});
                return true;
            });
        REQUIRE(error.empty());
        return released;
    };
    const std::vector<Released> run{{0x5000, 1, Enable | OneWord}};

    NativeQmdScheduler shared;
    REQUIRE(signal(shared, 3).empty());

    NativeQmdScheduler own{NativeQmdScheduler::OwnTable{}};
    own.CopyStates(shared);
    REQUIRE(signal(own, 7) == run);
    REQUIRE(signal(own, 7).empty());
    REQUIRE(signal(shared, 7) == run);

    NativeQmdScheduler other{NativeQmdScheduler::OwnTable{}};
    REQUIRE(signal(other, 7).empty());
    REQUIRE(signal(other, 3) == run);
}

TEST_CASE("A QMD scheduler takes back what an attempt changed and keeps what one committed",
          "[video_core][native_qmd]") {
    constexpr Address first = 0x40000;
    constexpr Address second = 0x40100;
    auto waiting = MakeQmd();
    waiting[4] = 1U << 14;
    SetRelease(waiting, 24, 0x5000, Enable | OneWord, 1);
    auto chained = MakeQmd();
    SetRelease(chained, 24, 0x5004, Enable | OneWord, 2);
    chained[15] = static_cast<Word>(first >> 8);
    chained[16] = 1 | (4U << 1);
    std::map<Address, Descriptor> memory{{first, waiting}, {second, chained}};
    bool unreadable{};
    const auto signal = [&](NativeQmdScheduler& scheduler, Address address, Word action) {
        std::vector<Released> released;
        const auto error = scheduler.Signal(
            address, action,
            [&](Address qmd_address, Descriptor& descriptor) {
                const auto it = memory.find(qmd_address);
                if (it == memory.end() || (unreadable && qmd_address == first)) {
                    return false;
                }
                descriptor = it->second;
                return true;
            },
            [&](Address destination, Word payload, Word flags) {
                released.push_back({destination, payload, flags});
                return true;
            });
        return std::make_pair(std::string{error}, released);
    };
    NativeQmdScheduler own{NativeQmdScheduler::OwnTable{}};
    NativeQmdScheduler reference{NativeQmdScheduler::OwnTable{}};
    REQUIRE(signal(own, first, 3).second.empty());
    REQUIRE(signal(reference, first, 3).second.empty());

    unreadable = true;
    own.BeginAttempt();
    REQUIRE_FALSE(signal(own, second, 3).first.empty());
    own.RollbackAttempt();
    REQUIRE(own.SameStates(reference));
    REQUIRE(own.StateCount() == 1);

    unreadable = false;
    own.BeginAttempt();
    const auto ran = signal(own, second, 3);
    own.CommitAttempt();
    const std::vector<Released> both{{0x5004, 2, Enable | OneWord}, {0x5000, 1, Enable | OneWord}};
    REQUIRE(ran.first.empty());
    REQUIRE(ran.second == both);
    REQUIRE(signal(reference, second, 3).second == both);
    REQUIRE(own.SameStates(reference));

    own.RollbackAttempt();
    REQUIRE(own.SameStates(reference));
}

TEST_CASE("A QMD scheduler takes back the history an attempt dropped at its limit",
          "[video_core][native_qmd]") {

    const Descriptor qmd = MakeQmd();
    Address unreadable = 0;
    const auto signal = [&](NativeQmdScheduler& scheduler, Address address) {
        return std::string{scheduler.Signal(
            address, 3,
            [&](Address qmd_address, Descriptor& descriptor) {
                descriptor = qmd;
                return qmd_address != unreadable;
            },
            [](Address, Word, Word) { return true; })};
    };
    NativeQmdScheduler own{NativeQmdScheduler::OwnTable{}};
    NativeQmdScheduler reference{NativeQmdScheduler::OwnTable{}};
    for (Address i = 0; i < 4096; ++i) {
        REQUIRE(signal(own, 0x100000 + i * 0x100).empty());
        REQUIRE(signal(reference, 0x100000 + i * 0x100).empty());
    }
    REQUIRE(own.StateCount() == 4096);

    unreadable = 0x900000;
    own.BeginAttempt();
    REQUIRE_FALSE(signal(own, unreadable).empty());
    own.RollbackAttempt();
    REQUIRE(own.StateCount() == 4096);
    REQUIRE(own.SameStates(reference));

    unreadable = 0;
    own.BeginAttempt();
    REQUIRE(signal(own, 0x900000).empty());
    own.CommitAttempt();
    REQUIRE(signal(reference, 0x900000).empty());
    REQUIRE(own.StateCount() == 1);
    REQUIRE(own.SameStates(reference));
}

TEST_CASE("The front's QMD view finds a release into a QMD through another GPU address",
          "[video_core][native_qmd]") {

    constexpr Address first = 0x10000;
    constexpr Address second = 0x11000;
    constexpr Address before = 0x50000;
    constexpr Address alias = 0x51000;
    constexpr Address word = 0x20000;
    constexpr Word Increment = Enable | OneWord | Reduction;
    constexpr Word Timestamped = Enable;
    const std::map<Address, Address> pages{
        {first, 0x7000}, {second, 0x9000}, {before, 0xa000}, {alias, 0x9000}, {word, 0x8000}};
    const auto signal = [&](Address destination, Word flags) {
        AliasedMemory memory;
        memory.pages = pages;
        auto qmd = MakeQmd();
        SetRelease(qmd, 24, Word(destination), flags, 1);
        qmd[15] = Word(second >> 8);
        qmd[16] = 1 | (3U << 1);
        auto dependent = MakeQmd();
        SetRelease(dependent, 24, Word(word), Enable | OneWord, 7);
        memory.Store(first, qmd);
        memory.Store(second, dependent);
        memory.device[0x8000] = {};
        auto split = std::make_unique<VideoCommon::GpuSplit>();
        auto view = std::make_unique<VideoCommon::FrontQmdView>();
        const NativeQmdScheduler back{NativeQmdScheduler::OwnTable{}};
        view->TakeOver(back);
        view->Signal(*split, memory, first, 3, nullptr);
        return view->Synced();
    };

    REQUIRE_FALSE(signal(second + 0x40, Increment));
    REQUIRE_FALSE(signal(alias + 0x40, Increment));
    REQUIRE_FALSE(signal(alias - 8, Timestamped));

    REQUIRE(signal(alias + 0x100, Increment));
    REQUIRE(signal(alias - 0x10, Timestamped));
}
