// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/cloud/manifest.h"
#include "core/cloud/provider.h"

namespace Core::Cloud {



struct CloudProfileLink {
    std::string profile_id{};
    std::string name{};

    std::filesystem::path root{};
    std::string account_uuid{};
    bool shared{};

    ProviderConfig provider{};
};


struct CloudBackup {
    std::string id{};
    std::string name{};
    ProviderConfig provider{};

    bool auto_backup{false};
};

struct CloudConfig {

    std::string device_id{};
    std::vector<CloudProfileLink> profiles{};
    std::vector<CloudBackup> backups{};
};


[[nodiscard]] std::string NewId();

[[nodiscard]] CloudConfig LoadCloudConfig(const std::filesystem::path& path);
[[nodiscard]] bool SaveCloudConfig(const std::filesystem::path& path, const CloudConfig& config);

[[nodiscard]] std::string PathToUtf8(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view text);

}
