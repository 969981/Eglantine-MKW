// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "core/cloud/hashing.h"
#include "core/cloud/local_host.h"
#include "core/cloud/manifest.h"
#include "core/cloud/sync_engine.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;

constexpr u64 OotTitle = 0x0400486024DEC000ULL;

class TempDirectory {
public:
    TempDirectory() {
        static u64 counter = 0;
        path = fs::temp_directory_path() / ("eglantine-sync-test-" + std::to_string(++counter) + "-" +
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

void Write(Host& host, std::string_view name, std::string_view body) {
    REQUIRE(host.Upload(name, Bytes(body)));
}

std::string Read(Host& host, std::string_view name) {
    std::vector<u8> data;
    const Status status = host.Download(name, data);
    INFO(name);
    INFO(status.message);
    REQUIRE(status);
    return Text(data);
}

std::vector<ManifestFile> Local(Host& local) {
    std::vector<ManifestFile> files;
    REQUIRE(ListLocalFiles(local, files));
    return files;
}

PushOptions Options() {
    return PushOptions{.device_id = "device-a", .last_played_utc = 1000, .keep_versions = 5};
}


struct Pushed {
    Manifest manifest{};
    CloudManifest cloud{};
};

Pushed PushAll(Host& cloud, Host& local, u64 title_id = OotTitle) {
    CloudManifest current{};
    REQUIRE(ReadCloudManifest(cloud, title_id, current));

    Pushed pushed{};
    const Status status =
        Push(cloud, local, title_id, current, Local(local), Options(), pushed.manifest);
    INFO(status.message);
    REQUIRE(status);
    REQUIRE(ReadCloudManifest(cloud, title_id, pushed.cloud));
    return pushed;
}
}

TEST_CASE("A first push lays out blobs and a manifest", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "slot one");
    Write(local, ".yuzu_save_size", "ignored");

    const Pushed pushed = PushAll(cloud, local);
    CHECK(pushed.manifest.version == 1);
    CHECK(pushed.manifest.files.size() == 1);
    CHECK(pushed.manifest.files[0].name == "save.bin");


    CHECK(Read(cloud, BlobPath(pushed.manifest.files[0].sha256)) == "slot one");
    Entry ignored{};
    CHECK(cloud.Stat("blobs/" + DigestToString(HashBytes(Bytes("ignored"))), ignored).error ==
          Error::NotFound);
}

TEST_CASE("A second device pulls the same save", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory first_pc;
    const TempDirectory second_pc;
    LocalHost cloud{cloud_dir.path};
    LocalHost pc1{first_pc.path};
    LocalHost pc2{second_pc.path};

    Write(pc1, "slot1.bin", "link");
    Write(pc1, "sub/slot2.bin", "zelda");
    const Pushed pushed = PushAll(cloud, pc1);

    const Status pulled = Pull(cloud, pc2, pushed.manifest);
    INFO(pulled.message);
    REQUIRE(pulled);
    CHECK(Read(pc2, "slot1.bin") == "link");
    CHECK(Read(pc2, "sub/slot2.bin") == "zelda");


    SyncState state{};
    state.cloud_version = pushed.manifest.version;
    state.files = pushed.manifest.files;
    std::string reason;
    CHECK(Decide(pushed.cloud, &state, Local(pc2), reason) == Decision::UpToDate);
}

TEST_CASE("Pull removes saves the cloud no longer lists", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "deleted.bin", "old slot");
    const Pushed pushed = PushAll(cloud, local);


    REQUIRE(local.Delete("deleted.bin"));
    Write(local, "kept.bin", "new slot");
    const Pushed next = PushAll(cloud, local);
    CHECK(next.manifest.version == 2);

    Write(local, "stale.bin", "left over on this device");
    REQUIRE(Pull(cloud, local, next.manifest));
    Entry stale{};
    CHECK(local.Stat("stale.bin", stale).error == Error::NotFound);
    CHECK(Read(local, "kept.bin") == "new slot");
    CHECK(pushed.manifest.version == 1);
}

TEST_CASE("Decide names the side that changed", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "v1");
    const Pushed pushed = PushAll(cloud, local);

    SyncState state{};
    state.cloud_version = pushed.manifest.version;
    state.files = pushed.manifest.files;

    std::string reason;
    CHECK(Decide(pushed.cloud, &state, Local(local), reason) == Decision::UpToDate);


    Write(local, "save.bin", "v2");
    CHECK(Decide(pushed.cloud, &state, Local(local), reason) == Decision::Push);


    const TempDirectory second_dir;
    LocalHost other_pc{second_dir.path};
    Write(other_pc, "save.bin", "v3");
    const Pushed cloud_moved = PushAll(cloud, other_pc);
    CHECK(Decide(cloud_moved.cloud, &state, Local(local), reason) == Decision::Conflict);


    const TempDirectory third_dir;
    LocalHost third{third_dir.path};
    REQUIRE(Pull(cloud, third, pushed.manifest));
    SyncState third_state{};
    third_state.cloud_version = pushed.manifest.version;
    third_state.files = pushed.manifest.files;
    CHECK(Decide(cloud_moved.cloud, &third_state, Local(third), reason) == Decision::Pull);
}

TEST_CASE("A first sync with unrelated local saves is a conflict", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "cloud side");
    const Pushed pushed = PushAll(cloud, local);

    const TempDirectory fresh_dir;
    LocalHost fresh{fresh_dir.path};
    Write(fresh, "save.bin", "this device side");

    std::string reason;
    CHECK(Decide(pushed.cloud, nullptr, Local(fresh), reason) == Decision::Conflict);
}

TEST_CASE("Push archives the manifest it replaced", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "v1");
    PushAll(cloud, local);
    Write(local, "save.bin", "v2");
    PushAll(cloud, local);

    std::vector<u8> archived;
    REQUIRE(cloud.Download(VersionManifestPath(OotTitle, 1), archived));
    std::string error;
    const auto manifest =
        ParseManifest(std::string_view{reinterpret_cast<const char*>(archived.data()),
                                       archived.size()},
                      error);
    REQUIRE(manifest.has_value());
    CHECK(manifest->version == 1);
}

TEST_CASE("An archived manifest restores the save it describes", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "v1");
    PushAll(cloud, local);
    Write(local, "save.bin", "v2");
    const Pushed second = PushAll(cloud, local);

    std::vector<u8> archived;
    REQUIRE(cloud.Download(VersionManifestPath(OotTitle, 1), archived));
    std::string error;
    const auto manifest = ParseManifest(
        std::string_view{reinterpret_cast<const char*>(archived.data()), archived.size()}, error);
    REQUIRE(manifest.has_value());
    REQUIRE(manifest->files.size() == 1);


    REQUIRE(Pull(cloud, local, *manifest));
    CHECK(Read(local, "save.bin") == "v1");

    Manifest written{};
    const Status pushed =
        Push(cloud, local, OotTitle, second.cloud, Local(local), Options(), written);
    INFO(pushed.message);
    REQUIRE(pushed);
    CHECK(written.version == 3);
    CHECK(SameFiles(written.files, manifest->files));
}

TEST_CASE("Push refuses to replace a manifest someone else wrote", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "v1");
    const Pushed first = PushAll(cloud, local);



    Write(local, "save.bin", "v2");
    PushAll(cloud, local);

    Write(local, "save.bin", "v3");
    Manifest written{};
    const Status status =
        Push(cloud, local, OotTitle, first.cloud, Local(local), Options(), written);
    CHECK(status.error == Error::PreconditionFailed);
}

TEST_CASE("Pull refuses damaged cloud data", "[cloud][sync]") {
    const TempDirectory cloud_dir;
    const TempDirectory pc_dir;
    LocalHost cloud{cloud_dir.path};
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "good");
    const Pushed pushed = PushAll(cloud, local);

    REQUIRE(cloud.Upload(BlobPath(pushed.manifest.files[0].sha256), Bytes("damaged")));

    const TempDirectory victim_dir;
    LocalHost victim{victim_dir.path};
    const Status status = Pull(cloud, victim, pushed.manifest);
    CHECK(status.error == Error::Protocol);
    Entry installed{};
    CHECK(victim.Stat("save.bin", installed).error == Error::NotFound);
}

TEST_CASE("BackupLocal keeps a play session before a conflict is resolved", "[cloud][sync]") {
    const TempDirectory pc_dir;
    const TempDirectory backup_dir;
    LocalHost local{pc_dir.path};

    Write(local, "save.bin", "mine");
    REQUIRE(BackupLocal(local, backup_dir.path));

    const auto data = fs::exists(backup_dir.path / "save.bin");
    REQUIRE(data);
    const auto text = [&] {
        std::vector<u8> bytes;
        LocalHost backup{backup_dir.path};
        REQUIRE(backup.Download("save.bin", bytes));
        return Text(bytes);
    }();
    CHECK(text == "mine");
}

TEST_CASE("Manifests from other people cannot escape the save folder", "[cloud][sync]") {
    std::string error;

    CHECK_FALSE(ParseManifest(R"({"format_version":1,"version":1,"files":[
        {"name":"../../etc/passwd","sha256":"00","size":1}]})",
                              error)
                    .has_value());
    CHECK_FALSE(ParseManifest(R"({"format_version":1,"version":1,"files":[
        {"name":"save.bin","sha256":"not-a-hash","size":1}]})",
                              error)
                    .has_value());
    CHECK_FALSE(ParseManifest(R"({"format_version":1,"version":1,"files":[
        {"name":"save.bin","sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","size":1},
        {"name":"save.bin","sha256":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","size":1}]})",
                              error)
                    .has_value());
    CHECK_FALSE(ParseManifest("not json", error).has_value());
}

TEST_CASE("The creator's blacklist keeps a title out of the shared saves", "[cloud][sync]") {
    std::string error;
    const auto profile = ParseProfile(R"({
        "format_version": 1,
        "profile_id": "p1",
        "name": "Chaos",
        "shared": true,
        "account_uuid": "aa",
        "creator_device_id": "device-a",
        "blacklist": ["0400486024dec000"]
    })",
                                     error);
    INFO(error);
    REQUIRE(profile.has_value());
    CHECK(IsBlacklisted(*profile, OotTitle));
    CHECK_FALSE(IsBlacklisted(*profile, 0x0100000000000001ULL));
    CHECK(profile->blacklist[0] == "0400486024DEC000");
}
