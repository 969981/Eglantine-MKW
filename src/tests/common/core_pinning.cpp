// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Adapted from https://github.com/zortos293/Lichii/commit/25f1beb3c9446c4de0f8f2c14dd4c2723cba4aeb

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/core_pinning.h"
#include "common/thread.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <sched.h>
#include <unistd.h>
#endif

TEST_CASE("CPU list parser accepts sysfs lists and rejects malformed ones", "[core_pinning]") {
    CHECK(Common::ParseCpuList("0-3,8,10-11") ==
          std::vector<u32>{0, 1, 2, 3, 8, 10, 11});
    CHECK(Common::ParseCpuList("8-11\n") == std::vector<u32>{8, 9, 10, 11});
    CHECK(Common::ParseCpuList("").empty());
    CHECK(Common::ParseCpuList("3-1").empty());
    CHECK(Common::ParseCpuList("0-5000").empty());
    CHECK(Common::ParseCpuList("0,,1").empty());
    CHECK(Common::ParseCpuList("x").empty());
}

TEST_CASE("GPU thread planning places front and back on separate physical cores",
          "[core_pinning]") {
    std::vector<Common::LogicalProcessor> hybrid;
    const std::array<u32, 4> p_cores{0, 4, 8, 12};
    for (u32 i = 0; i < 4; ++i) {
        hybrid.push_back({i * 2, p_cores[i], 1, 0});
        hybrid.push_back({i * 2 + 1, p_cores[i], 1, 0});
    }
    for (u32 i = 0; i < 4; ++i) {
        hybrid.push_back({8 + i, 20 + i, 0, 0});
    }
    const Common::GpuThreadPinning plan = Common::PlanGpuThreadPinning(hybrid);
    CHECK(plan.performance_cores == 4);
    CHECK(plan.front == std::vector<u32>{2, 3});
    CHECK(plan.back == std::vector<u32>{4, 5});
    CHECK(plan.render == plan.guest);
    for (const u32 cpu : {0U, 1U, 6U, 7U, 8U, 9U, 10U, 11U}) {
        CHECK(std::ranges::find(plan.guest, cpu) != plan.guest.end());
    }
    for (const u32 cpu : plan.front) {
        CHECK(std::ranges::find(plan.back, cpu) == plan.back.end());
        CHECK(std::ranges::find(plan.guest, cpu) == plan.guest.end());
    }
    for (const u32 cpu : plan.back) {
        CHECK(std::ranges::find(plan.guest, cpu) == plan.guest.end());
    }
}

TEST_CASE("GPU thread planning reserves render core only on eight-core hosts", "[core_pinning]") {
    std::vector<Common::LogicalProcessor> eight;
    for (u32 core = 0; core < 8; ++core) {
        eight.push_back({core * 2, core, 1, 0});
        eight.push_back({core * 2 + 1, core, 1, 0});
    }
    const Common::GpuThreadPinning dedicated = Common::PlanGpuThreadPinning(eight);
    CHECK(dedicated.render_core_dedicated);
    CHECK(dedicated.front == std::vector<u32>{2, 3});
    CHECK(dedicated.back == std::vector<u32>{4, 5});
    CHECK(dedicated.render == std::vector<u32>{6, 7});
    CHECK(std::ranges::find(dedicated.guest, 6U) == dedicated.guest.end());
    CHECK(std::ranges::find(dedicated.guest, 8U) != dedicated.guest.end());

    std::vector<Common::LogicalProcessor> six = eight;
    six.resize(12);
    const Common::GpuThreadPinning shared = Common::PlanGpuThreadPinning(six);
    CHECK_FALSE(shared.render_core_dedicated);
    CHECK(shared.front == std::vector<u32>{2, 3});
    CHECK(shared.back == std::vector<u32>{4, 5});
    CHECK(shared.render == shared.guest);
}

TEST_CASE("GPU thread planning falls back without enough distinct cores", "[core_pinning]") {
    CHECK(Common::PlanGpuThreadPinning({}).front.empty());
    std::vector<Common::LogicalProcessor> two;
    two.push_back({0, 0, 1, 0});
    two.push_back({1, 0, 1, 0});
    two.push_back({2, 1, 1, 0});
    two.push_back({3, 1, 1, 0});
    const Common::GpuThreadPinning small = Common::PlanGpuThreadPinning(two);
    CHECK(small.front.empty());
    CHECK(small.back.empty());
    std::vector<Common::LogicalProcessor> four_smt;
    for (u32 i = 0; i < 4; ++i) {
        four_smt.push_back({i * 2, i, 1, 0});
        four_smt.push_back({i * 2 + 1, i, 1, 0});
    }
    const Common::GpuThreadPinning fallback = Common::PlanGpuThreadPinning(four_smt);
    CHECK(fallback.front.empty());
    CHECK(fallback.back.empty());
}

TEST_CASE("NVN thread planning gives each busy thread its own physical core", "[core_pinning]") {
    std::vector<Common::LogicalProcessor> eight;
    for (u32 core = 0; core < 8; ++core) {
        eight.push_back({core, core, 1, 0});
        eight.push_back({core + 8, core, 1, 0});
    }
    const Common::NvnThreadPinning plan = Common::PlanNvnThreadPinning(eight);
    REQUIRE(plan.guest.size() == Common::NvnGuestCoreThreads);
    for (u32 i = 0; i < Common::NvnGuestCoreThreads; ++i) {
        CHECK(plan.guest[i] == std::vector<u32>{i, i + 8});
    }
    CHECK(plan.replay == std::vector<u32>{6, 14});
    CHECK(plan.encode == std::vector<u32>{7, 15});
}

TEST_CASE("NVN thread planning needs eight fast cores behind one cache", "[core_pinning]") {
    CHECK(Common::PlanNvnThreadPinning({}).guest.empty());
    std::vector<Common::LogicalProcessor> split;
    std::vector<Common::LogicalProcessor> hybrid;
    std::vector<Common::LogicalProcessor> uneven;
    for (u32 core = 0; core < 12; ++core) {
        split.push_back({core, core, 1, core / 6});
        hybrid.push_back({core, core, static_cast<u8>(core < 6 ? 1 : 0), 0});
        uneven.push_back({core, core, 1, core < 4 ? 0U : 1U});
    }
    CHECK(Common::PlanNvnThreadPinning(split).guest.empty());
    CHECK(Common::PlanNvnThreadPinning(hybrid).guest.empty());
    const Common::NvnThreadPinning plan = Common::PlanNvnThreadPinning(uneven);
    REQUIRE(plan.guest.size() == Common::NvnGuestCoreThreads);
    CHECK(plan.guest.front() == std::vector<u32>{4});
    CHECK(plan.encode == std::vector<u32>{11});
}

namespace {

std::vector<Common::LogicalProcessor> Ccds(const std::vector<u32>& sizes, u32 threads = 2) {
    std::vector<Common::LogicalProcessor> processors;
    u32 cores = 0;
    for (const u32 size : sizes) {
        cores += size;
    }
    for (u32 thread = 0; thread < threads; ++thread) {
        u32 core = 0;
        for (u32 ccd = 0; ccd < sizes.size(); ++ccd) {
            for (u32 i = 0; i < sizes[ccd]; ++i, ++core) {
                processors.push_back(
                    {thread * cores + core, ccd * 8 + i, 1, ccd, 32768, threads * sizes[ccd]});
            }
        }
    }
    return processors;
}

bool IsSplit(const std::vector<Common::LogicalProcessor>& processors) {
    const Common::GpuThreadPinning plan = Common::PlanSplitCcdPinning(processors);
    const bool split = !plan.guest_cores.empty();
    CHECK(plan.front.empty() == !split);
    CHECK(plan.gpu_worker.empty() == !split);
    return split;
}

}

TEST_CASE("Two CCDs of six cores split GPU threads and guest cores", "[core_pinning]") {
    const auto processors = Ccds({6, 6});
    const Common::GpuThreadPinning plan = Common::PlanSplitCcdPinning(processors);
    CHECK(plan.performance_cores == 12);
    CHECK(plan.domain_cores == 6);
    CHECK(plan.render_core_dedicated);
    CHECK(plan.front == std::vector<u32>{1, 13});
    CHECK(plan.back == std::vector<u32>{2, 14});
    CHECK(plan.render == std::vector<u32>{3, 15});
    CHECK(plan.gpu_worker == std::vector<u32>{0, 12, 4, 16, 5, 17});
    CHECK(plan.guest == std::vector<u32>{6, 18, 7, 19, 8, 20, 9, 21, 10, 22, 11, 23});
    REQUIRE(plan.guest_cores.size() == 6);
    for (u32 core = 0; core < 6; ++core) {
        CHECK(plan.guest_cores[core] == std::vector<u32>{6 + core, 18 + core});
    }
    CHECK(Common::PlanNvnThreadPinning(processors).guest.empty());
}

TEST_CASE("The split plan needs two equal CCDs with all twelve cores", "[core_pinning]") {
    CHECK(IsSplit(Ccds({6, 6})));
    CHECK_FALSE(IsSplit({}));
    const std::vector<std::vector<u32>> others{{6},    {8},    {4, 4},       {8, 8},
                                               {4, 8}, {6, 8}, {6, 6, 6, 6}, {3, 3, 3, 3}};
    for (const std::vector<u32>& sizes : others) {
        CHECK_FALSE(IsSplit(Ccds(sizes)));
    }
    auto processors = Ccds({6, 6});
    SECTION("limited to some of the cores") {
        std::erase_if(processors, [](const auto& processor) { return processor.id % 12 == 11; });
        CHECK_FALSE(IsSplit(processors));
        std::erase_if(processors, [](const auto& processor) { return processor.id % 12 >= 6; });
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("limited to six cores of each larger CCD") {
        processors = Ccds({8, 8});
        std::erase_if(processors, [](const auto& processor) { return processor.core % 8 >= 6; });
        REQUIRE(processors.size() == 24);
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("limited to one processor of each core") {
        std::erase_if(processors, [](const auto& processor) { return processor.id >= 12; });
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("without SMT") {
        const Common::GpuThreadPinning plan = Common::PlanSplitCcdPinning(Ccds({6, 6}, 1));
        CHECK(plan.back == std::vector<u32>{2});
        REQUIRE(plan.guest_cores.size() == 6);
        CHECK(plan.guest_cores[5] == std::vector<u32>{11});
    }
    SECTION("one CCD with more cache") {
        for (auto& processor : processors) {
            processor.cache_size = processor.cache_domain == 0 ? 98304 : 32768;
        }
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("cache unknown") {
        for (auto& processor : processors) {
            processor.cache_size = 0;
        }
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("one CCD of slower cores") {
        for (auto& processor : processors) {
            processor.efficiency_class = processor.cache_domain == 0 ? 1 : 0;
        }
        CHECK_FALSE(IsSplit(processors));
    }
    SECTION("two packages") {
        for (auto& processor : processors) {
            processor.core |= processor.cache_domain << 16;
        }
        CHECK_FALSE(IsSplit(processors));
    }
}

TEST_CASE("NVN thread planning stays inside a restricted CPU mask", "[core_pinning]") {
    auto processors = Ccds({8});
    std::erase_if(processors, [](const auto& processor) { return processor.id >= 8; });
    const Common::NvnThreadPinning plan = Common::PlanNvnThreadPinning(processors);
    REQUIRE(plan.guest.size() == Common::NvnGuestCoreThreads);
    CHECK(plan.guest.front() == std::vector<u32>{0});
    CHECK(plan.replay == std::vector<u32>{6});
    CHECK(plan.encode == std::vector<u32>{7});
    std::erase_if(processors, [](const auto& processor) { return processor.id == 3; });
    CHECK(Common::PlanNvnThreadPinning(processors).guest.empty());
}

TEST_CASE("Four fast and four slow cores share fast cores across NVN guests",
          "[core_pinning]") {
    std::vector<Common::LogicalProcessor> hybrid;
    for (u32 cpu = 0; cpu < 12; ++cpu) {
        const bool fast = cpu < 8;
        hybrid.push_back({cpu, fast ? cpu / 2 * 4 : 8 + cpu, static_cast<u8>(fast ? 1 : 0), 0,
                          12288, 12});
    }
    CHECK_FALSE(IsSplit(hybrid));
    const auto nvn = Common::PlanNvnThreadPinning(hybrid);
    REQUIRE(nvn.guest.size() == Common::NvnGuestCoreThreads);
    for (const auto& mask : nvn.guest) {
        CHECK(mask == std::vector<u32>{0, 1, 2, 3, 4, 5, 6, 7});
    }
    CHECK(nvn.replay == std::vector<u32>{8, 9, 10, 11});
    CHECK(nvn.encode == nvn.replay);
    const Common::GpuThreadPinning plan = Common::PlanGpuThreadPinning(hybrid);
    CHECK(plan.front == std::vector<u32>{2, 3});
    CHECK(plan.back == std::vector<u32>{4, 5});
    CHECK(plan.guest == std::vector<u32>{0, 1, 6, 7, 8, 9, 10, 11});
}

TEST_CASE("NVN shared performance cores require a complete hybrid cache domain", "[core_pinning]") {
    std::vector<Common::LogicalProcessor> cpus;
    for (u32 cpu = 0; cpu < 12; ++cpu) {
        const bool fast = cpu >= 4;
        cpus.push_back({cpu + 8, fast ? 4 + cpu % 4 : cpu, static_cast<u8>(fast), 8, 12288, 12});
    }
    const auto plan = Common::PlanNvnThreadPinning(cpus);
    REQUIRE(plan.guest.size() == Common::NvnGuestCoreThreads);
    CHECK(plan.guest[0] == std::vector<u32>{12, 13, 14, 15, 16, 17, 18, 19});
    CHECK(plan.encode == std::vector<u32>{8, 9, 10, 11});
    SECTION("missing sibling") {
        cpus.pop_back();
    }
    SECTION("two caches") {
        cpus[0].cache_domain = 0;
    }
    SECTION("missing topology") {
        cpus[3].cache_processors = 0;
    }
    SECTION("no efficiency classification") {
        for (auto& cpu : cpus) {
            cpu.efficiency_class = 1;
        }
    }
    SECTION("shared core ID across performance classes") {
        cpus.front().core = cpus.back().core;
    }
    SECTION("incomplete allowed cache") {
        for (auto& cpu : cpus) {
            cpu.cache_processors = 16;
        }
    }
    CHECK(Common::PlanNvnThreadPinning(cpus).guest.empty());
}

TEST_CASE("The L3 cache is found by its level, not its position", "[core_pinning]") {
    namespace fs = std::filesystem;
    const fs::path cpu = fs::temp_directory_path() /
                         ("eglantine-l3-test-" + std::to_string(std::random_device{}()));
    const auto cache = [&](const char* index, const char* level, const char* shared) {
        fs::create_directories(cpu / "cache" / index);
        std::ofstream{cpu / "cache" / index / "level"} << level << '\n';
        if (shared != nullptr) {
            std::ofstream{cpu / "cache" / index / "shared_cpu_list"} << shared << '\n';
        }
    };
    CHECK_FALSE(Common::ReadL3Cache(cpu));
    cache("index0", "1", "8,24");
    cache("index3", "2", "8,24");
    CHECK_FALSE(Common::ReadL3Cache(cpu));
    cache("index2", "3", nullptr);
    CHECK_FALSE(Common::ReadL3Cache(cpu));
    cache("index2", "3", "8-15,24-31");
    auto l3 = Common::ReadL3Cache(cpu);
    REQUIRE(l3);
    CHECK(l3->domain == 8);
    CHECK(l3->size == 0);
    CHECK(l3->processors == 16);
    std::ofstream{cpu / "cache" / "index2" / "size"} << "32768K\n";
    l3 = Common::ReadL3Cache(cpu);
    REQUIRE(l3);
    CHECK(l3->size == 32768);
    fs::remove_all(cpu);
}

#if defined(__linux__) && !defined(__ANDROID__)
TEST_CASE("Only threads that inherited an NVN pin lose it", "[core_pinning]") {
    const auto affinity = [](pid_t tid) {
        cpu_set_t set;
        CPU_ZERO(&set);
        sched_getaffinity(tid, sizeof(set), &set);
        return set;
    };
    const auto equal = [](const cpu_set_t& a, const cpu_set_t& b) { return CPU_EQUAL(&a, &b) != 0; };
    const cpu_set_t process = affinity(getpid());
    cpu_set_t own;
    CPU_ZERO(&own);
    for (int cpu = 0; cpu < CPU_SETSIZE && CPU_COUNT(&own) < 3; ++cpu) {
        if (CPU_ISSET(cpu, &process)) {
            CPU_SET(cpu, &own);
        }
    }
    bool pinned{};
    bool inherited{};
    bool cleared{};
    bool kept_before{};
    bool kept_after{};
    bool replay_kept{};
    bool late_encode{};
    std::thread{[&] {
        const Common::NvnPinnedThread replay{Common::NvnPinnedThread::Replay};
        sched_setaffinity(0, sizeof(own), &own);
        std::atomic<bool> release{};
        std::atomic<pid_t> bound_tid{};
        std::thread bound{[&] {
            bound_tid = gettid();
            while (!release) {
                std::this_thread::yield();
            }
            Common::SetCurrentThreadName("Bound");
            kept_before = equal(affinity(0), own);
        }};
        while (bound_tid == 0) {
            std::this_thread::yield();
        }
        sched_setaffinity(0, sizeof(process), &process);
        Common::PinNvnThreads();
        const cpu_set_t pin = affinity(0);
        pinned = !equal(pin, process);
        std::thread{[&] {
            Common::SetCurrentThreadName("NvnEncode");
            const Common::NvnPinnedThread encode{Common::NvnPinnedThread::Encode};
            const auto mask = affinity(0);
            late_encode = !equal(mask, process);
        }}.join();
        std::thread{[&] {
            inherited = equal(affinity(0), pin);
            Common::SetCurrentThreadName("Late");
            cleared = equal(affinity(0), process);
            sched_setaffinity(0, sizeof(own), &own);
            Common::SetCurrentThreadName("Own");
            kept_after = equal(affinity(0), own);
        }}.join();
        Common::SetCurrentThreadName("Replay");
        replay_kept = equal(affinity(0), pin);
        release = true;
        bound.join();
    }}.join();
    if (!pinned) {
        SKIP("this CPU has no NVN placement");
    }
    CHECK(inherited);
    CHECK(cleared);
    CHECK(kept_before);
    CHECK(kept_after);
    CHECK(replay_kept);
    CHECK(late_encode);
}
#endif
