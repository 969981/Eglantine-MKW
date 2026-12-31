// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Core::Cloud {


struct ManifestFile {
    std::string name{};
    std::string sha256{};
    u64 size{};
};


struct Manifest {
    u64 version{};
    std::string last_writer_device_id{};

    s64 last_played_utc{};
    std::vector<ManifestFile> files{};

    [[nodiscard]] const ManifestFile* Find(std::string_view name) const;
};


struct Profile {
    std::string profile_id{};
    std::string name{};
    bool shared{};

    std::string account_uuid{};

    std::string creator_device_id{};

    std::string timezone{};

    std::vector<std::string> blacklist{};
};


struct SyncState {
    std::string profile_id{};
    u64 title_id{};
    u64 cloud_version{};
    std::vector<ManifestFile> files{};
};

[[nodiscard]] std::string SerializeManifest(const Manifest& manifest);
[[nodiscard]] std::optional<Manifest> ParseManifest(std::string_view text, std::string& error);
[[nodiscard]] std::optional<Manifest> LoadManifest(const std::filesystem::path& path,
                                                   std::string& error);

[[nodiscard]] std::string SerializeProfile(const Profile& profile);
[[nodiscard]] std::optional<Profile> ParseProfile(std::string_view text, std::string& error);

[[nodiscard]] std::string SerializeState(const SyncState& state);
[[nodiscard]] std::optional<SyncState> ParseState(std::string_view text, std::string& error);
[[nodiscard]] std::optional<SyncState> LoadState(const std::filesystem::path& path,
                                                 std::string& error);
[[nodiscard]] bool SaveState(const std::filesystem::path& path, const SyncState& state);


[[nodiscard]] std::string FormatTitleId(u64 title_id);
[[nodiscard]] std::optional<u64> ParseTitleIdString(std::string_view text);

[[nodiscard]] bool IsBlacklisted(const Profile& profile, u64 title_id);

}
