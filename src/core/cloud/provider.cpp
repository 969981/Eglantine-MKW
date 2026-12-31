// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/provider.h"

namespace Core::Cloud {

namespace {
constexpr u16 FtpPort = 21;
constexpr u16 SftpPort = 22;
constexpr u16 WebdavPort = 80;
constexpr u16 SmbPort = 445;
}

const char* ToString(ProviderKind kind) {
    switch (kind) {
    case ProviderKind::Folder:
        return "folder";
    case ProviderKind::Rclone:
        return "rclone";
    case ProviderKind::Ftp:
        return "ftp";
    case ProviderKind::Sftp:
        return "sftp";
    case ProviderKind::Webdav:
        return "webdav";
    case ProviderKind::Smb:
        return "smb";
    }
    return "folder";
}

const char* ToString(ProviderAuth auth) {
    switch (auth) {
    case ProviderAuth::Password:
        return "password";
    case ProviderAuth::PublicKey:
        return "public_key";
    case ProviderAuth::Guest:
        return "guest";
    case ProviderAuth::Anonymous:
        return "anonymous";
    case ProviderAuth::None:
        return "none";
    }
    return "password";
}

std::optional<ProviderKind> ParseProviderKind(std::string_view text) {
    if (text == "folder") {
        return ProviderKind::Folder;
    }
    if (text == "rclone") {
        return ProviderKind::Rclone;
    }
    if (text == "ftp") {
        return ProviderKind::Ftp;
    }
    if (text == "sftp") {
        return ProviderKind::Sftp;
    }
    if (text == "webdav") {
        return ProviderKind::Webdav;
    }
    if (text == "smb") {
        return ProviderKind::Smb;
    }
    return std::nullopt;
}

std::optional<ProviderAuth> ParseProviderAuth(std::string_view text) {
    if (text == "password") {
        return ProviderAuth::Password;
    }
    if (text == "public_key") {
        return ProviderAuth::PublicKey;
    }
    if (text == "guest") {
        return ProviderAuth::Guest;
    }
    if (text == "anonymous") {
        return ProviderAuth::Anonymous;
    }
    if (text == "none") {
        return ProviderAuth::None;
    }
    return std::nullopt;
}

const char* ProviderDisplayName(ProviderKind kind) {
    switch (kind) {
    case ProviderKind::Folder:
        return "Folder";
    case ProviderKind::Rclone:
        return "rclone";
    case ProviderKind::Ftp:
        return "FTP";
    case ProviderKind::Sftp:
        return "SFTP";
    case ProviderKind::Webdav:
        return "WebDAV";
    case ProviderKind::Smb:
        return "SMB/CIFS";
    }
    return "Folder";
}

u16 DefaultPort(ProviderKind kind) {
    switch (kind) {
    case ProviderKind::Ftp:
        return FtpPort;
    case ProviderKind::Sftp:
        return SftpPort;
    case ProviderKind::Webdav:
        return WebdavPort;
    case ProviderKind::Smb:
        return SmbPort;
    default:
        return 0;
    }
}

u16 ProviderConfig::EffectivePort() const {
    return port != 0 ? port : DefaultPort(kind);
}

}
