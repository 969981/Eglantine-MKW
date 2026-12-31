// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <string>

#include "core/cloud/avatar.h"
#include "core/cloud/config.h"
#include "core/cloud/manager.h"
#include "core/cloud/manifest.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;

class TempDirectory {
public:
    TempDirectory() {
        static u64 counter = 0;
        path = fs::temp_directory_path() / ("eglantine-profile-test-" + std::to_string(++counter) +
                                            "-" + std::to_string(reinterpret_cast<uintptr_t>(this)));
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

fs::path ConfigPath(const TempDirectory& directory) {
    return directory.path / "cloud" / "profiles.json";
}
}

TEST_CASE("The first run makes a device id and keeps it", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path config_path = ConfigPath(directory);

    Manager manager{config_path};
    REQUIRE(manager.Load());
    CHECK(manager.DeviceId().size() == 32);
    CHECK(fs::exists(config_path));

    const std::string device_id = manager.DeviceId();
    Manager reloaded{config_path};
    REQUIRE(reloaded.Load());
    CHECK(reloaded.DeviceId() == device_id);
}

TEST_CASE("Creating a cloud folder writes its profile", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "shared";
    fs::create_directories(root);

    Manager manager{ConfigPath(directory)};
    REQUIRE(manager.Load());

    CloudProfileLink link{};
    const Status added = manager.AddProfile(root, true, "Chaos", link);
    INFO(added.message);
    REQUIRE(added);

    CHECK(link.shared);
    CHECK(link.name == "Chaos");
    CHECK(link.account_uuid.size() == 32);
    CHECK(fs::exists(root / "profile.json"));

    Profile profile{};
    REQUIRE(manager.ReadProfileAt(root, profile));
    CHECK(profile.profile_id == link.profile_id);
    CHECK(profile.name == "Chaos");
    CHECK(profile.shared);
    CHECK(profile.account_uuid == link.account_uuid);
    CHECK(profile.creator_device_id == manager.DeviceId());


    Manager reloaded{ConfigPath(directory)};
    REQUIRE(reloaded.Load());
    REQUIRE(reloaded.Config().profiles.size() == 1);
    CHECK(reloaded.Config().profiles[0].profile_id == link.profile_id);
    CHECK(reloaded.Config().profiles[0].root == root);
}

TEST_CASE("Joining a friend's cloud folder uses their account id", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "friend";
    fs::create_directories(root);


    Profile theirs{};
    theirs.profile_id = "0123456789abcdef0123456789abcdef";
    theirs.name = "Zelda";
    theirs.shared = true;
    theirs.account_uuid = "fedcba9876543210fedcba9876543210";
    theirs.creator_device_id = "their-device";

    const std::string text = SerializeProfile(theirs);
    {
        FILE* file = std::fopen((root / "profile.json").string().c_str(), "wb");
        REQUIRE(file != nullptr);
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }

    Manager manager{ConfigPath(directory)};
    REQUIRE(manager.Load());

    CloudProfileLink link{};
    REQUIRE(manager.AddProfile(root, false, {}, link));
    CHECK(link.profile_id == theirs.profile_id);
    CHECK(link.account_uuid == theirs.account_uuid);
    CHECK(link.name == "Zelda");


    CloudProfileLink again{};
    REQUIRE(manager.AddProfile(root, false, {}, again));
    CHECK(again.profile_id == theirs.profile_id);
    CHECK(manager.Config().profiles.size() == 1);


    CloudProfileLink third{};
    REQUIRE(manager.AddProfile(root / ".", false, {}, third));
    CHECK(manager.Config().profiles.size() == 1);
}

TEST_CASE("A folder cannot hold two linked profiles", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "shared";
    fs::create_directories(root);

    Manager manager{ConfigPath(directory)};
    REQUIRE(manager.Load());

    CloudProfileLink first{};
    REQUIRE(manager.AddProfile(root, true, "Chaos", first));


    Profile other{};
    other.profile_id = "1111111111111111111111111111aaaa";
    other.name = "Other";
    other.shared = true;
    other.account_uuid = "2222222222222222222222222222bbbb";
    const std::string text = SerializeProfile(other);
    FILE* file = std::fopen((root / "profile.json").string().c_str(), "wb");
    REQUIRE(file != nullptr);
    std::fwrite(text.data(), 1, text.size(), file);
    std::fclose(file);

    CloudProfileLink second{};
    CHECK(manager.AddProfile(root, false, {}, second).error == Error::PreconditionFailed);
}

TEST_CASE("A plain folder is not a cloud account", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "just a folder";
    fs::create_directories(root);

    Manager manager{ConfigPath(directory)};
    REQUIRE(manager.Load());

    CloudProfileLink link{};
    CHECK(manager.AddProfile(root, false, {}, link).error == Error::NotFound);
    CHECK(manager.AddProfile(directory.path / "missing", true, "Chaos", link).error ==
          Error::NotFound);
    CHECK(manager.AddProfile(root, true, "", link).error == Error::Protocol);
}

TEST_CASE("The profile picture lives in the folder", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "shared";
    fs::create_directories(root);

    CHECK_FALSE(LoadProfileAvatar(root).has_value());

    const std::array<u8, 4> jpeg{0xFF, 0xD8, 0xFF, 0xE0};
    REQUIRE(SaveProfileAvatar(root, jpeg));
    CHECK(fs::exists(root / ProfileAvatarFileName));

    const auto loaded = LoadProfileAvatar(root);
    REQUIRE(loaded.has_value());
    CHECK(std::equal(loaded->begin(), loaded->end(), jpeg.begin(), jpeg.end()));

    CHECK_FALSE(SaveProfileAvatar(root, {}));
}

TEST_CASE("Provider settings survive a save and reload", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path config_path = ConfigPath(directory);

    Manager manager{config_path};
    REQUIRE(manager.Load());

    CloudProfileLink link{};
    link.profile_id = "0123456789abcdef0123456789abcdef";
    link.name = "Shared";
    link.account_uuid = "fedcba9876543210fedcba9876543210";
    link.shared = true;
    link.root = directory.path / "unused";
    link.provider.kind = ProviderKind::Sftp;
    link.provider.name = "Home server";
    link.provider.url = "ssh.example.com";
    link.provider.port = 2222;
    link.provider.path = "saves/eglantine";
    link.provider.auth = ProviderAuth::PublicKey;
    link.provider.username = "someone";
    link.provider.private_key = "-----BEGIN OPENSSH PRIVATE KEY-----";
    link.provider.key_passphrase = "secret";

    CloudConfig config{};
    config.device_id = "device";
    config.profiles.push_back(link);
    REQUIRE(SaveCloudConfig(config_path, config));

    const CloudConfig reloaded = LoadCloudConfig(config_path);
    REQUIRE(reloaded.profiles.size() == 1);
    const CloudProfileLink& loaded = reloaded.profiles[0];
    CHECK(loaded.provider.kind == ProviderKind::Sftp);
    CHECK(loaded.provider.name == "Home server");
    CHECK(loaded.provider.url == "ssh.example.com");
    CHECK(loaded.provider.port == 2222);
    CHECK(loaded.provider.EffectivePort() == 2222);
    CHECK(loaded.provider.auth == ProviderAuth::PublicKey);
    CHECK(loaded.provider.private_key == link.provider.private_key);
    CHECK(loaded.provider.path == "saves/eglantine");
}

TEST_CASE("A network provider is linked before its backend exists", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path config_path = ConfigPath(directory);

    Manager manager{config_path};
    REQUIRE(manager.Load());

    ProviderConfig config{};
    config.kind = ProviderKind::Sftp;
    config.url = "ssh.example.com";
    config.port = 22;
    config.username = "omar";
    config.auth = ProviderAuth::PublicKey;
    config.private_key = "-----BEGIN OPENSSH PRIVATE KEY-----";

    CloudProfileLink link{};
    const Status added = manager.AddProviderLink(config, "Server", link);
    INFO(added.message);
    REQUIRE(added);
    CHECK(link.provider.kind == ProviderKind::Sftp);
    CHECK(link.root.empty());
    CHECK(link.account_uuid.size() == 32);

    CloudProfileLink again{};
    CHECK(manager.AddProviderLink(config, "Server", again).error == Error::PreconditionFailed);

    Manager reloaded{config_path};
    REQUIRE(reloaded.Load());
    REQUIRE(reloaded.Config().profiles.size() == 1);
    CHECK(reloaded.Config().profiles[0].provider.kind == ProviderKind::Sftp);

    ProviderConfig other{};
    other.kind = ProviderKind::Ftp;
    other.url = "ftp.example.com";
    CloudProfileLink third{};
    REQUIRE(manager.AddProviderLink(other, "FTP", third));
    CHECK(manager.Config().profiles.size() == 2);
}

TEST_CASE("Backup locations survive a save and reload", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path config_path = ConfigPath(directory);

    Manager manager{config_path};
    REQUIRE(manager.Load());

    ProviderConfig config{};
    config.kind = ProviderKind::Webdav;
    config.name = "Nextcloud";
    config.url = "https://cloud.example.com/remote.php/dav/files/me";

    CloudBackup backup{};
    const Status added = manager.AddBackup(config, "My saves", backup);
    INFO(added.message);
    REQUIRE(added);
    CHECK(backup.id.size() == 32);
    CHECK(manager.Backups().size() == 1);
    CHECK_FALSE(backup.auto_backup);

    REQUIRE(manager.UpdateBackup(backup.id, config, true));
    CHECK(manager.FindBackup(backup.id)->auto_backup);

    CloudBackup again{};
    CHECK(manager.AddBackup(config, "My saves", again).error == Error::PreconditionFailed);

    Manager reloaded{config_path};
    REQUIRE(reloaded.Load());
    REQUIRE(reloaded.Backups().size() == 1);
    CHECK(reloaded.Backups()[0].provider.kind == ProviderKind::Webdav);
    CHECK(reloaded.Backups()[0].provider.url == config.url);
    CHECK(reloaded.Backups()[0].name == "My saves");
    CHECK(reloaded.Backups()[0].auto_backup);

    CHECK(reloaded.FindBackup(backup.id).has_value());
    REQUIRE(reloaded.RemoveBackup(backup.id));
    CHECK(reloaded.Backups().empty());
    CHECK(reloaded.RemoveBackup(backup.id).error == Error::NotFound);
}

TEST_CASE("A link without provider settings is a folder", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path config_path = ConfigPath(directory);
    fs::create_directories(config_path.parent_path());

    const std::string legacy = R"({"format_version":1,"device_id":"device","profiles":[
        {"profile_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","name":"Old","root":"/tmp/shared",
         "account_uuid":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","shared":true}]})";
    FILE* file = std::fopen(config_path.string().c_str(), "wb");
    REQUIRE(file != nullptr);
    std::fwrite(legacy.data(), 1, legacy.size(), file);
    std::fclose(file);

    const CloudConfig config = LoadCloudConfig(config_path);
    REQUIRE(config.profiles.size() == 1);
    CHECK(config.profiles[0].provider.kind == ProviderKind::Folder);
    CHECK(config.profiles[0].provider.path == "/tmp/shared");
}

TEST_CASE("Removing a cloud account leaves the folder alone", "[cloud][profiles]") {
    const TempDirectory directory;
    const fs::path root = directory.path / "shared";
    fs::create_directories(root);

    Manager manager{ConfigPath(directory)};
    REQUIRE(manager.Load());

    CloudProfileLink link{};
    REQUIRE(manager.AddProfile(root, true, "Chaos", link));
    REQUIRE(manager.RemoveProfile(link.profile_id));

    CHECK(manager.Config().profiles.empty());
    CHECK(fs::exists(root / "profile.json"));

    Manager reloaded{ConfigPath(directory)};
    REQUIRE(reloaded.Load());
    CHECK(reloaded.Config().profiles.empty());
    CHECK(manager.RemoveProfile(link.profile_id).error == Error::NotFound);
}
