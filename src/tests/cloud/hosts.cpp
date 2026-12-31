// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "core/cloud/hashing.h"
#include "core/cloud/host.h"
#include "core/cloud/local_host.h"
#include "core/cloud/rclone_host.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;

class TempDirectory {
public:
    TempDirectory() {
        static u64 counter = 0;
        path = fs::temp_directory_path() /
               ("eglantine-cloud-test-" + std::to_string(++counter) + "-" +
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

std::span<const u8> Bytes(std::string_view text) {
    return {reinterpret_cast<const u8*>(text.data()), text.size()};
}

std::string Text(std::span<const u8> data) {
    return std::string{reinterpret_cast<const char*>(data.data()), data.size()};
}

std::vector<std::string> ListPaths(const Host& host, std::string_view prefix = {}) {
    std::vector<Entry> entries;
    const Status status = host.List(prefix, entries);
    REQUIRE(status);
    std::vector<std::string> paths;
    paths.reserve(entries.size());
    for (const Entry& entry : entries) {
        paths.push_back(entry.path);
    }
    return paths;
}
}

TEST_CASE("Cloud paths stay inside the save folder", "[cloud]") {
    CHECK(IsValidPath("manifest.json"));
    CHECK(IsValidPath("saves/0100ABCD/manifest.json"));
    CHECK(IsValidPath("versions/1/2/save.bin"));

    CHECK_FALSE(IsValidPath(""));
    CHECK_FALSE(IsValidPath("/absolute"));
    CHECK_FALSE(IsValidPath("trailing/"));
    CHECK_FALSE(IsValidPath("empty//segment"));
    CHECK_FALSE(IsValidPath("../escape"));
    CHECK_FALSE(IsValidPath("a/../../b"));
    CHECK_FALSE(IsValidPath("./hidden"));
    CHECK_FALSE(IsValidPath("windows\\separator"));
    CHECK_FALSE(IsValidPath("stream:name"));
    CHECK_FALSE(IsValidPath("trailing space "));
    CHECK_FALSE(IsValidPath(std::string(300, 'a')));
    CHECK_FALSE(IsValidPath("control\x01char"));
}

TEST_CASE("Cloud path joining keeps the prefix", "[cloud]") {
    CHECK(JoinPath("", "a.json") == "a.json");
    CHECK(JoinPath("saves/1", "a.json") == "saves/1/a.json");
}

TEST_CASE("LocalHost stores and returns a save", "[cloud]") {
    const TempDirectory directory;
    LocalHost host{directory.path};

    const std::string body = "save contents";
    Entry written{};
    REQUIRE(host.Upload("saves/title/manifest.json", Bytes(body), {}, &written));
    CHECK(written.path == "saves/title/manifest.json");
    CHECK(written.size == body.size());
    REQUIRE(written.revision.has_value());
    CHECK(written.revision->size() == 64);
    CHECK(*written.revision == DigestToString(HashBytes(Bytes(body))));

    Entry stat{};
    REQUIRE(host.Stat("saves/title/manifest.json", stat));
    CHECK(stat.size == body.size());
    CHECK(stat.revision == written.revision);

    std::vector<u8> downloaded;
    Entry meta{};
    REQUIRE(host.Download("saves/title/manifest.json", downloaded, &meta));
    CHECK(Text(downloaded) == body);
    CHECK(meta.revision == written.revision);

    CHECK(ListPaths(host) ==
          std::vector<std::string>{"saves", "saves/title", "saves/title/manifest.json"});
    CHECK(ListPaths(host, "saves") ==
          std::vector<std::string>{"saves/title", "saves/title/manifest.json"});

    REQUIRE(host.Delete("saves/title/manifest.json"));
    CHECK_FALSE(host.Stat("saves/title/manifest.json", stat));
}

TEST_CASE("LocalHost refuses invalid remote paths", "[cloud]") {
    const TempDirectory directory;
    LocalHost host{directory.path};

    Entry entry{};
    std::vector<Entry> entries;
    CHECK(host.Stat("../outside", entry).error == Error::Protocol);
    CHECK(host.Upload("../outside", Bytes("x")).error == Error::Protocol);
    CHECK(host.List("../outside", entries).error == Error::Protocol);
}

TEST_CASE("LocalHost preconditions protect the lock file", "[cloud]") {
    const TempDirectory directory;
    LocalHost host{directory.path};

    REQUIRE(host.SupportsPreconditions());

    Precondition absent{};
    absent.kind = Precondition::Kind::Absent;
    REQUIRE(host.Upload("claims/device.json", Bytes("first"), absent));
    CHECK(host.Upload("claims/device.json", Bytes("second"), absent).error ==
          Error::PreconditionFailed);

    std::vector<u8> downloaded;
    REQUIRE(host.Download("claims/device.json", downloaded));
    CHECK(Text(downloaded) == "first");

    Entry current{};
    REQUIRE(host.Stat("claims/device.json", current));
    REQUIRE(current.revision.has_value());

    Precondition wrong{};
    wrong.kind = Precondition::Kind::Match;
    wrong.revision = "not-the-current-revision";
    CHECK(host.Upload("claims/device.json", Bytes("third"), wrong).error ==
          Error::PreconditionFailed);

    Precondition right{};
    right.kind = Precondition::Kind::Match;
    right.revision = *current.revision;
    REQUIRE(host.Upload("claims/device.json", Bytes("third"), right));
    REQUIRE(host.Download("claims/device.json", downloaded));
    CHECK(Text(downloaded) == "third");


    fs::recursive_directory_iterator it{directory.path};
    for (const auto& item : it) {
        CHECK(item.path().filename().string().find(".eglantine-tmp") == std::string::npos);
    }
}

TEST_CASE("LocalHost reports missing files, not empty ones", "[cloud]") {
    const TempDirectory directory;
    LocalHost host{directory.path};

    Entry entry{};
    CHECK(host.Stat("absent.json", entry).error == Error::NotFound);

    std::vector<Entry> entries;
    CHECK(host.List("absent-dir", entries).error == Error::NotFound);

    std::vector<u8> downloaded;
    CHECK(host.Download("absent.json", downloaded).error == Error::NotFound);
    CHECK(host.Delete("absent.json").error == Error::NotFound);
}

TEST_CASE("RcloneHost round-trips like any other host", "[cloud][rclone]") {
    const TempDirectory directory;
    RcloneHost host{RcloneConfig{.remote = directory.path.string()}};

    Entry root{};
    const Status reachable = host.Stat("", root);
    if (!reachable) {
        if (reachable.error == Error::Io && reachable.message.find("could not start") !=
                                                std::string::npos) {
            SUCCEED("rclone is not installed here");
            return;
        }
        INFO(reachable.message);
        FAIL("cannot reach the rclone remote");
        return;
    }

    CHECK_FALSE(host.SupportsPreconditions());
    CHECK_FALSE(host.HostUtc().has_value());

    const std::string body = "shared save";
    REQUIRE(host.Upload("saves/title/save.bin", Bytes(body)));

    Entry stat{};
    REQUIRE(host.Stat("saves/title/save.bin", stat));
    CHECK_FALSE(stat.is_dir);
    CHECK(stat.size == body.size());
    CHECK_FALSE(stat.host_time.has_value());

    std::vector<u8> downloaded;
    REQUIRE(host.Download("saves/title/save.bin", downloaded));
    CHECK(Text(downloaded) == body);

    std::vector<Entry> entries;
    REQUIRE(host.List("", entries));
    const auto has = [&entries](std::string_view path) {
        return std::ranges::any_of(entries, [path](const Entry& entry) {
            return entry.path == path;
        });
    };
    CHECK(has("saves/title/save.bin"));
    CHECK(has("saves/title"));


    Precondition absent{};
    absent.kind = Precondition::Kind::Absent;
    CHECK(host.Upload("claims/device.json", Bytes("x"), absent).error == Error::Unsupported);

    REQUIRE(host.Delete("saves/title/save.bin"));
    CHECK(host.Stat("saves/title/save.bin", stat).error == Error::NotFound);
}
