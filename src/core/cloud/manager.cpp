// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/manager.h"

#include <algorithm>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include "core/cloud/local_files.h"
#include "core/cloud/local_host.h"

namespace Core::Cloud {

namespace fs = std::filesystem;

namespace {
constexpr std::string_view ProfileFileName = "profile.json";
}

Manager::Manager(fs::path config_path_) : config_path{std::move(config_path_)} {}

Status Manager::Load() {
    config = LoadCloudConfig(config_path);
    if (!config.device_id.empty()) {
        return Status::Ok();
    }

    config.device_id = NewId();
    return Save();
}

Status Manager::Save() {
    return SaveCloudConfig(config_path, config)
               ? Status::Ok()
               : Status::Fail(Error::Io, "cannot write " + config_path.string());
}

Status Manager::ReadProfileAt(const fs::path& root, Profile& out) const {
    if (root.empty()) {
        return Status::Fail(Error::Protocol, "no folder given");
    }
    LocalHost host{root};
    return ReadProfileAt(host, {}, out);
}

Status Manager::ReadProfileAt(Host& host, std::string_view base, Profile& out) const {
    const std::string path = JoinPath(base, std::string{ProfileFileName});

    std::vector<u8> data;
    const Status downloaded = host.Download(path, data);
    if (!downloaded) {
        if (downloaded.error == Error::NotFound) {
            return Status::Fail(Error::NotFound, "no profile.json here");
        }
        return downloaded;
    }

    std::string error;
    const auto profile = ParseProfile(
        std::string_view{reinterpret_cast<const char*>(data.data()), data.size()}, error);
    if (!profile) {
        return Status::Fail(Error::Protocol, error);
    }

    out = *profile;
    return Status::Ok();
}

Status Manager::AddProfile(const fs::path& root, bool create, std::string_view name,
                           CloudProfileLink& out, std::string_view account_uuid,
                           const ProviderConfig& provider) {
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) {
        return Status::Fail(Error::NotFound, "that folder does not exist");
    }

    ProviderConfig provider_config = provider;
    provider_config.kind = ProviderKind::Folder;
    provider_config.path = PathToUtf8(root);

    LocalHost host{root};
    return AddProfile(host, {}, create, name, out, account_uuid, provider_config);
}

Status Manager::AddProfile(Host& host, std::string_view base, bool create, std::string_view name,
                           CloudProfileLink& out, std::string_view account_uuid,
                           const ProviderConfig& provider) {
    Profile profile{};
    const Status read = ReadProfileAt(host, base, profile);
    if (!read && read.error != Error::NotFound) {
        return read;
    }


    for (const CloudProfileLink& link : config.profiles) {
        bool same_place = false;
        if (provider.kind == ProviderKind::Folder && !link.root.empty()) {
            same_place = link.root == fs::path{provider.path};
            if (!same_place) {
                std::error_code same;
                same_place = fs::equivalent(link.root, fs::path{provider.path}, same) && !same;
            }
        } else if (link.provider.kind == provider.kind && link.provider.url == provider.url &&
                   link.provider.path == provider.path) {
            same_place = true;
        }

        if (!same_place) {
            continue;
        }
        if (read && link.profile_id == profile.profile_id) {
            out = link;
            return Status::Ok();
        }
        return Status::Fail(Error::PreconditionFailed, "that place is already added");
    }

    if (read) {
        if (std::ranges::any_of(config.profiles, [&](const CloudProfileLink& link) {
                return link.profile_id == profile.profile_id;
            })) {
            return Status::Fail(Error::PreconditionFailed, "that cloud account is already added");
        }
        if (profile.shared && profile.account_uuid.empty()) {
            return Status::Fail(Error::Protocol, "the shared profile has no account id");
        }
    } else {
        if (!create) {
            return Status::Fail(Error::NotFound, "no profile.json in this folder");
        }
        if (name.empty()) {
            return Status::Fail(Error::Protocol, "the name is empty");
        }

        profile.profile_id = NewId();
        profile.name = std::string{name};
        profile.shared = true;
        profile.account_uuid = account_uuid.empty() ? NewId() : std::string{account_uuid};
        profile.creator_device_id = config.device_id;

        const std::string text = SerializeProfile(profile);
        const Status written = host.Upload(
            JoinPath(base, std::string{ProfileFileName}),
            std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()});
        if (!written) {
            return written;
        }
    }

    CloudProfileLink link{};
    link.profile_id = profile.profile_id;
    link.name = profile.name;
    link.root = provider.kind == ProviderKind::Folder ? fs::path{provider.path} : fs::path{};
    link.account_uuid = profile.account_uuid;
    link.shared = profile.shared;
    link.provider = provider;

    config.profiles.push_back(link);
    if (const Status saved = Save(); !saved) {
        config.profiles.pop_back();
        return saved;
    }

    out = std::move(link);
    return Status::Ok();
}

Status Manager::AddProviderLink(const ProviderConfig& provider, std::string_view name,
                                CloudProfileLink& out, std::string_view account_uuid) {
    if (name.empty()) {
        return Status::Fail(Error::Protocol, "the name is empty");
    }
    if (provider.IsLocal()) {
        return Status::Fail(Error::Protocol, "local folders are linked with AddProfile");
    }
    for (const CloudProfileLink& link : config.profiles) {
        if (link.provider.kind == provider.kind && link.provider.url == provider.url &&
            link.provider.path == provider.path) {
            return Status::Fail(Error::PreconditionFailed, "that provider is already added");
        }
    }

    CloudProfileLink link{};
    link.profile_id = NewId();
    link.name = std::string{name};
    link.account_uuid = account_uuid.empty() ? NewId() : std::string{account_uuid};
    link.shared = true;
    link.provider = provider;

    config.profiles.push_back(link);
    if (const Status saved = Save(); !saved) {
        config.profiles.pop_back();
        return saved;
    }

    out = std::move(link);
    return Status::Ok();
}

Status Manager::AddBackup(const ProviderConfig& provider, std::string_view name,
                          CloudBackup& out) {
    for (const CloudBackup& backup : config.backups) {
        if (backup.provider.kind == provider.kind && backup.provider.url == provider.url &&
            backup.provider.path == provider.path) {
            return Status::Fail(Error::PreconditionFailed, "that location is already added");
        }
    }

    CloudBackup backup{};
    backup.id = NewId();
    backup.name = name.empty() ? provider.name : std::string{name};
    backup.provider = provider;

    config.backups.push_back(backup);
    if (const Status saved = Save(); !saved) {
        config.backups.pop_back();
        return saved;
    }

    out = std::move(backup);
    return Status::Ok();
}

Status Manager::UpdateBackup(std::string_view id, const ProviderConfig& provider,
                             bool auto_backup) {
    const auto it = std::ranges::find(config.backups, id, &CloudBackup::id);
    if (it == config.backups.end()) {
        return Status::Fail(Error::NotFound, "no such backup");
    }


    it->provider = provider;
    it->auto_backup = auto_backup;
    return Save();
}

Status Manager::RemoveBackup(std::string_view id) {
    const auto it = std::ranges::find(config.backups, id, &CloudBackup::id);
    if (it == config.backups.end()) {
        return Status::Fail(Error::NotFound, "no such backup");
    }
    config.backups.erase(it);
    return Save();
}

std::optional<CloudBackup> Manager::FindBackup(std::string_view id) const {
    const auto it = std::ranges::find(config.backups, id, &CloudBackup::id);
    if (it == config.backups.end()) {
        return std::nullopt;
    }
    return *it;
}

Status Manager::RemoveProfile(std::string_view profile_id) {
    const auto it = std::ranges::find(config.profiles, profile_id, &CloudProfileLink::profile_id);
    if (it == config.profiles.end()) {
        return Status::Fail(Error::NotFound, "no such cloud account");
    }

    config.profiles.erase(it);
    return Save();
}

std::optional<CloudProfileLink> Manager::FindByAccount(std::string_view account_uuid) const {
    const auto it = std::ranges::find(config.profiles, account_uuid, &CloudProfileLink::account_uuid);
    if (it == config.profiles.end()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<CloudProfileLink> Manager::Find(std::string_view profile_id) const {
    const auto it = std::ranges::find(config.profiles, profile_id, &CloudProfileLink::profile_id);
    if (it == config.profiles.end()) {
        return std::nullopt;
    }
    return *it;
}

}
