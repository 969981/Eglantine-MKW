// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "core/cloud/config.h"
#include "core/cloud/host.h"
#include "core/cloud/manifest.h"

namespace Core::Cloud {





class Manager {
public:
    explicit Manager(std::filesystem::path config_path);


    Status Load();

    [[nodiscard]] const CloudConfig& Config() const {
        return config;
    }
    [[nodiscard]] const std::string& DeviceId() const {
        return config.device_id;
    }


    Status ReadProfileAt(const std::filesystem::path& root, Profile& out) const;


    Status ReadProfileAt(Host& host, std::string_view base, Profile& out) const;




    Status AddProfile(const std::filesystem::path& root, bool create, std::string_view name,
                      CloudProfileLink& out, std::string_view account_uuid = {},
                      const ProviderConfig& provider = {});


    Status AddProfile(Host& host, std::string_view base, bool create, std::string_view name,
                      CloudProfileLink& out, std::string_view account_uuid = {},
                      const ProviderConfig& provider = {});



    Status AddProviderLink(const ProviderConfig& provider, std::string_view name,
                           CloudProfileLink& out, std::string_view account_uuid = {});


    Status RemoveProfile(std::string_view profile_id);

    [[nodiscard]] std::optional<CloudProfileLink> Find(std::string_view profile_id) const;


    Status AddBackup(const ProviderConfig& provider, std::string_view name, CloudBackup& out);
    Status RemoveBackup(std::string_view id);
    Status UpdateBackup(std::string_view id, const ProviderConfig& provider, bool auto_backup);
    [[nodiscard]] std::optional<CloudBackup> FindBackup(std::string_view id) const;
    [[nodiscard]] const std::vector<CloudBackup>& Backups() const {
        return config.backups;
    }
    [[nodiscard]] std::optional<CloudProfileLink> FindByAccount(std::string_view account_uuid) const;

private:
    Status Save();

    std::filesystem::path config_path;
    CloudConfig config;
};

}
