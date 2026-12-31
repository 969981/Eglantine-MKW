// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "common/common_types.h"

namespace Core::Cloud {


enum class ProviderKind {
    Folder,
    Rclone,
    Ftp,
    Sftp,
    Webdav,
    Smb,
};


enum class ProviderAuth {
    Password,
    PublicKey,
    Guest,
    Anonymous,
    None,
};

struct ProviderConfig {
    ProviderKind kind{ProviderKind::Folder};

    std::string name{};

    std::string url{};

    u16 port{};

    std::string path{};
    ProviderAuth auth{ProviderAuth::Password};
    std::string username{};
    std::string password{};

    std::string domain{};

    std::string private_key{};
    std::string key_passphrase{};

    bool allow_insecure{};

    [[nodiscard]] bool IsLocal() const {
        return kind == ProviderKind::Folder;
    }
    [[nodiscard]] u16 EffectivePort() const;
};

[[nodiscard]] const char* ToString(ProviderKind kind);
[[nodiscard]] const char* ToString(ProviderAuth auth);
[[nodiscard]] std::optional<ProviderKind> ParseProviderKind(std::string_view text);
[[nodiscard]] std::optional<ProviderAuth> ParseProviderAuth(std::string_view text);
[[nodiscard]] const char* ProviderDisplayName(ProviderKind kind);
[[nodiscard]] u16 DefaultPort(ProviderKind kind);

}
