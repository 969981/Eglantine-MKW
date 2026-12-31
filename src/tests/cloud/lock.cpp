// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

#include "core/cloud/local_host.h"
#include "core/cloud/lock.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;
using namespace std::chrono_literals;

class TempDirectory {
public:
    TempDirectory() {
        static u64 counter = 0;
        path = fs::temp_directory_path() / ("eglantine-lock-test-" + std::to_string(++counter) + "-" +
                                            std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(path);
    }

    ~TempDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    fs::path path;
};
}

TEST_CASE("An empty profile is taken straight away", "[cloud][lock]") {
    const TempDirectory host_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{host_dir.path};
    LocalHost pc{pc_dir.path};

    Lock lock{cloud, "profile", "device-a", "Sam", "sam-pc"};
    const Lock::Result result = lock.Acquire(20ms, 200ms);

    INFO(result.message);
    REQUIRE(result.state == Lock::State::Granted);
    CHECK(lock.Held());
    CHECK(result.holder.device_id == "device-a");

    Entry claim{};
    CHECK(cloud.Stat(Lock::ClaimPath("device-a"), claim));

    lock.Release();
    CHECK_FALSE(lock.Held());
    CHECK(cloud.Stat(Lock::ClaimPath("device-a"), claim).error == Error::NotFound);
}

TEST_CASE("A holder that keeps heartbeating keeps the profile", "[cloud][lock]") {
    const TempDirectory host_dir;
    LocalHost host_a{host_dir.path};
    LocalHost host_b{host_dir.path};

    Lock holder{host_a, "profile", "device-a", "Sam", "sam-pc"};
    REQUIRE(holder.Acquire(20ms, 200ms).state == Lock::State::Granted);

    std::atomic<bool> stop{false};
    std::thread beat{[&] {
        while (!stop.load()) {
            (void)holder.Heartbeat();
            std::this_thread::sleep_for(20ms);
        }
    }};

    Lock other{host_b, "profile", "device-b", "Alex", "alex-pc"};
    const Lock::Result result = other.Acquire(20ms, 400ms);
    stop.store(true);
    beat.join();

    CHECK(result.state == Lock::State::Denied);
    CHECK(result.holder.device_id == "device-a");
    CHECK(result.message.find("Sam") != std::string::npos);
    CHECK(result.message.find("sam-pc") != std::string::npos);
    CHECK_FALSE(other.Held());
}

TEST_CASE("A crashed holder's claim goes stale", "[cloud][lock]") {
    const TempDirectory host_dir;
    LocalHost host_a{host_dir.path};
    LocalHost host_b{host_dir.path};

    Lock crashed{host_a, "profile", "device-a", "Sam", "sam-pc"};
    REQUIRE(crashed.Acquire(20ms, 200ms).state == Lock::State::Granted);


    Lock other{host_b, "profile", "device-b", "Alex", "alex-pc"};
    const Lock::Result result = other.Acquire(20ms, 200ms);

    INFO(result.message);
    CHECK(result.state == Lock::State::Granted);
    CHECK(other.Held());


    Entry claim{};
    CHECK(host_b.Stat(Lock::ClaimPath("device-a"), claim));
}

TEST_CASE("A claim that is taken away costs the holder the lock", "[cloud][lock]") {
    const TempDirectory host_dir;
    LocalHost host{host_dir.path};

    Lock lock{host, "profile", "device-a", "Sam", "sam-pc"};
    REQUIRE(lock.Acquire(20ms, 200ms).state == Lock::State::Granted);
    REQUIRE(host.Delete(Lock::ClaimPath("device-a")));

    const Lock::Result beat = lock.Heartbeat();
    CHECK(beat.state == Lock::State::Failed);
    CHECK_FALSE(lock.Held());
}
