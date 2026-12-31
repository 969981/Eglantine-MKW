// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "core/cloud/config.h"
#include "core/cloud/host.h"
#include "core/cloud/host_factory.h"
#include "core/cloud/manager.h"
#include "core/cloud/provider.h"
#include "core/cloud/sync_runner.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;

struct LiveEnv {
    std::string url;
    std::string user;
    std::string password;
};

std::optional<LiveEnv> ReadLiveEnv() {
    const char* url = std::getenv("EGLANTINE_TEST_WEBDAV_URL");
    const char* user = std::getenv("EGLANTINE_TEST_WEBDAV_USER");
    const char* password = std::getenv("EGLANTINE_TEST_WEBDAV_PASSWORD");
    if (url == nullptr || user == nullptr || password == nullptr) {
        return std::nullopt;
    }
    return LiveEnv{url, user, password};
}

ProviderConfig LiveConfig(const LiveEnv& env) {
    ProviderConfig config{};
    config.kind = ProviderKind::Webdav;
    config.name = "Live WebDAV";
    config.url = env.url;
    config.username = env.user;
    config.password = env.password;
    config.auth = ProviderAuth::Password;
    return config;
}

std::span<const u8> Bytes(std::string_view text) {
    return {reinterpret_cast<const u8*>(text.data()), text.size()};
}

std::string Text(std::span<const u8> data) {
    return std::string{reinterpret_cast<const char*>(data.data()), data.size()};
}

struct TempDir {
    fs::path path;
    TempDir() {
        static u64 counter = 0;
        path = fs::temp_directory_path() /
               ("eglantine-webdav-test-" + std::to_string(++counter) + "-" +
                std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void WriteLocal(const fs::path& path, std::string_view body) {
    fs::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    REQUIRE(out.good());
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
}
}

TEST_CASE("Live WebDAV host round-trips files", "[cloud][webdav-live]") {
    const auto env = ReadLiveEnv();
    if (!env) {
        SKIP("set EGLANTINE_TEST_WEBDAV_URL, EGLANTINE_TEST_WEBDAV_USER and "
             "EGLANTINE_TEST_WEBDAV_PASSWORD to run live WebDAV tests");
    }
    REQUIRE(ProviderIsAvailable(ProviderKind::Webdav));
    OpenedHost opened;
    std::string error;
    const Status status = OpenHost(LiveConfig(*env), {}, opened, error);
    INFO(status.message);
    INFO(error);
    REQUIRE(status);
    REQUIRE(opened.host != nullptr);
    Host& host = *opened.host;
    CHECK(host.Name().starts_with("webdav://"));
    CHECK_FALSE(host.SupportsPreconditions());
    CHECK_FALSE(host.HostUtc().has_value());

    REQUIRE(host.Upload("a.txt", Bytes("hello")));
    REQUIRE(host.Upload("a.txt", Bytes("world!")));
    Entry stat{};
    REQUIRE(host.Stat("a.txt", stat));
    CHECK_FALSE(stat.is_dir);
    CHECK(stat.size == 6);
    std::vector<u8> data;
    REQUIRE(host.Download("a.txt", data));
    CHECK(Text(data) == "world!");

    const std::string nested = "nested folder/b.bin";
    REQUIRE(host.Upload(nested, std::span<const u8>{
                                    reinterpret_cast<const u8*>("\x00\x01\x02"),
                                    3}));

    std::vector<Entry> entries;
    REQUIRE(host.List("", entries));
    const auto listed = [&](std::string_view name) {
        return std::any_of(entries.begin(), entries.end(),
                           [&](const Entry& entry) { return entry.path == name; });
    };
    CHECK(listed("a.txt"));
    CHECK(listed(nested));

    Entry missing{};
    CHECK(host.Stat("missing.txt", missing).error == Error::NotFound);
    CHECK(host.Download("missing.txt", data).error == Error::NotFound);
    CHECK(host.Delete("missing.txt").error == Error::NotFound);
    CHECK(host.Stat("../escape", missing).error == Error::Protocol);
    CHECK(host.Upload("../escape", Bytes("x")).error == Error::Protocol);
    Precondition absent{};
    absent.kind = Precondition::Kind::Absent;
    CHECK(host.Upload("conditional.txt", Bytes("x"), absent).error == Error::Unsupported);

    REQUIRE(host.Delete("a.txt"));
    CHECK(host.Stat("a.txt", missing).error == Error::NotFound);
    REQUIRE(host.Delete(nested));
}

TEST_CASE("Live WebDAV carries a cloud profile and a save", "[cloud][webdav-live]") {
    const auto env = ReadLiveEnv();
    if (!env) {
        SKIP("set EGLANTINE_TEST_WEBDAV_URL, EGLANTINE_TEST_WEBDAV_USER and "
             "EGLANTINE_TEST_WEBDAV_PASSWORD to run live WebDAV tests");
    }
    const TempDir temp;
    const ProviderConfig config = LiveConfig(*env);
    OpenedHost opened;
    std::string error;
    REQUIRE(OpenHost(config, {}, opened, error));

    Manager manager{temp.path / "cloud" / "profiles.json"};
    REQUIRE(manager.Load());
    CloudProfileLink link{};
    const Status added = manager.AddProfile(*opened.host, opened.base, true, "WebDAV Shared", link,
                                            {}, config);
    INFO(added.message);
    REQUIRE(added);
    CHECK(link.provider.kind == ProviderKind::Webdav);
    CHECK(link.provider.url == config.url);

    constexpr u64 title = 0x0400486024DEC000ULL;
    const fs::path local = temp.path / "local-save";
    const fs::path state = temp.path / "state" / "save.json";
    WriteLocal(local / "slot.bin", "webdav save");
    SyncTarget target{};
    target.host = opened.host.get();
    target.profile_id = link.profile_id;
    target.title_id = title;
    target.local_dir = local;
    target.state_path = state;
    target.device_id = manager.DeviceId();
    target.now_utc = 1000;
    SyncResult result{};
    const Status pushed = RunSync(target, temp.path / "conflicts", result);
    INFO(pushed.message);
    REQUIRE(pushed);
    CHECK(result.decision == Decision::Push);

    const fs::path other = temp.path / "other-save";
    const fs::path other_state = temp.path / "state2" / "save.json";
    target.local_dir = other;
    target.state_path = other_state;
    target.device_id = "other-device";
    const Status pulled = RunSync(target, temp.path / "conflicts", result);
    INFO(pulled.message);
    REQUIRE(pulled);
    CHECK(result.decision == Decision::Pull);
    std::ifstream in{other / "slot.bin", std::ios::binary};
    const std::string restored{std::istreambuf_iterator<char>{in},
                               std::istreambuf_iterator<char>{}};
    CHECK(restored == "webdav save");
}
