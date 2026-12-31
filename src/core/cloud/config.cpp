// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/config.h"

#include <algorithm>
#include <span>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

#include "common/uuid.h"
#include "core/cloud/local_files.h"

namespace Core::Cloud {

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {
constexpr s64 FormatVersion = 1;

Json ProviderToJson(const ProviderConfig& provider) {
    return Json{
        {"kind", ToString(provider.kind)},
        {"name", provider.name},
        {"url", provider.url},
        {"port", provider.port},
        {"path", provider.path},
        {"auth", ToString(provider.auth)},
        {"username", provider.username},
        {"password", provider.password},
        {"domain", provider.domain},
        {"private_key", provider.private_key},
        {"key_passphrase", provider.key_passphrase},
        {"allow_insecure", provider.allow_insecure},
    };
}

ProviderConfig ProviderFromJson(const Json& json) {
    ProviderConfig provider{};
    provider.kind = ParseProviderKind(json.value("kind", std::string{"folder"}))
                        .value_or(ProviderKind::Folder);
    provider.name = json.value("name", std::string{});
    provider.url = json.value("url", std::string{});
    provider.port = static_cast<u16>(json.value("port", 0U));
    provider.path = json.value("path", std::string{});
    provider.auth = ParseProviderAuth(json.value("auth", std::string{"password"}))
                        .value_or(ProviderAuth::Password);
    provider.username = json.value("username", std::string{});
    provider.password = json.value("password", std::string{});
    provider.domain = json.value("domain", std::string{});
    provider.private_key = json.value("private_key", std::string{});
    provider.key_passphrase = json.value("key_passphrase", std::string{});
    provider.allow_insecure = json.value("allow_insecure", false);
    return provider;
}

bool IsSafeId(std::string_view id) {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    return std::ranges::all_of(id, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               c == '-' || c == '_';
    });
}
}

std::string NewId() {
    return Common::UUID::MakeRandom().RawString();
}

std::string PathToUtf8(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

fs::path PathFromUtf8(std::string_view text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

CloudConfig LoadCloudConfig(const fs::path& path) {
    CloudConfig config{};

    const auto data = ReadLocalFile(path);
    if (!data) {
        return config;
    }

    const Json parsed = Json::parse(
        std::string_view{reinterpret_cast<const char*>(data->data()), data->size()}, nullptr,
        false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        parsed.value("format_version", s64{0}) != FormatVersion) {
        return config;
    }

    config.device_id = parsed.value("device_id", std::string{});
    if (!IsSafeId(config.device_id)) {
        config.device_id.clear();
    }

    const auto profiles = parsed.find("profiles");
    if (profiles == parsed.end() || !profiles->is_array()) {
        return config;
    }

    for (const Json& item : *profiles) {
        if (!item.is_object()) {
            continue;
        }
        CloudProfileLink link{};
        link.profile_id = item.value("profile_id", std::string{});
        link.name = item.value("name", std::string{});
        link.root = PathFromUtf8(item.value("root", std::string{}));
        link.account_uuid = item.value("account_uuid", std::string{});
        link.shared = item.value("shared", false);

        const auto provider = item.find("provider");
        if (provider != item.end() && provider->is_object()) {
            link.provider = ProviderFromJson(*provider);
        } else {

            link.provider.kind = ProviderKind::Folder;
            link.provider.path = PathToUtf8(link.root);
        }
        if (link.provider.path.empty()) {
            link.provider.path = PathToUtf8(link.root);
        }

        if (!IsSafeId(link.profile_id) ||
            (link.root.empty() && link.provider.path.empty() && link.provider.url.empty())) {
            continue;
        }
        config.profiles.push_back(std::move(link));
    }

    const auto backups = parsed.find("backups");
    if (backups != parsed.end() && backups->is_array()) {
        for (const Json& item : *backups) {
            if (!item.is_object()) {
                continue;
            }
            CloudBackup backup{};
            backup.id = item.value("id", std::string{});
            backup.name = item.value("name", std::string{});
            backup.auto_backup = item.value("auto_backup", false);
            if (!IsSafeId(backup.id)) {
                continue;
            }
            if (const auto provider = item.find("provider"); provider != item.end()) {
                backup.provider = ProviderFromJson(*provider);
            }
            config.backups.push_back(std::move(backup));
        }
    }
    return config;
}

bool SaveCloudConfig(const fs::path& path, const CloudConfig& config) {
    Json profiles = Json::array();
    for (const CloudProfileLink& link : config.profiles) {
        profiles.push_back(Json{
            {"profile_id", link.profile_id},
            {"name", link.name},
            {"root", PathToUtf8(link.root)},
            {"account_uuid", link.account_uuid},
            {"shared", link.shared},
            {"provider", ProviderToJson(link.provider)},
        });
    }

    Json backups = Json::array();
    for (const CloudBackup& backup : config.backups) {
        backups.push_back(Json{
            {"id", backup.id},
            {"name", backup.name},
            {"auto_backup", backup.auto_backup},
            {"provider", ProviderToJson(backup.provider)},
        });
    }

    const Json json{
        {"format_version", FormatVersion},
        {"device_id", config.device_id},
        {"profiles", profiles},
        {"backups", backups},
    };
    const std::string text = json.dump(2);
    return WriteLocalFileAtomically(
        path, std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()});
}

}
