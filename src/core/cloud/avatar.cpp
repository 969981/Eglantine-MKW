// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/avatar.h"

#include "core/cloud/local_files.h"

namespace Core::Cloud {

namespace {
constexpr u64 MaxAvatarSize = 1024 * 1024;
}

std::optional<std::vector<u8>> LoadProfileAvatar(const std::filesystem::path& profile_root) {
    if (profile_root.empty()) {
        return std::nullopt;
    }
    const auto data = ReadLocalFile(profile_root / ProfileAvatarFileName);
    if (!data || data->empty() || data->size() > MaxAvatarSize) {
        return std::nullopt;
    }
    return data;
}

bool SaveProfileAvatar(const std::filesystem::path& profile_root, std::span<const u8> jpeg_data) {
    if (profile_root.empty() || jpeg_data.empty() || jpeg_data.size() > MaxAvatarSize) {
        return false;
    }
    return WriteLocalFileAtomically(profile_root / ProfileAvatarFileName, jpeg_data);
}

}
