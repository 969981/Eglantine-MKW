// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/manifest.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <system_error>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "core/cloud/host.h"
#include "core/cloud/local_files.h"

namespace Core::Cloud {

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {
constexpr s64 FormatVersion = 1;
constexpr size_t MaxFiles = 10000;
constexpr size_t DigestLength = 64;

bool IsHex(std::string_view text, size_t length) {
    if (text.size() != length) {
        return false;
    }
    return std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

std::string Lowercase(std::string_view text) {
    std::string out{text};
    std::ranges::transform(out, out.begin(),
                           [](char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool ParseFiles(const Json& array, std::vector<ManifestFile>& out, std::string& error) {
    if (!array.is_array()) {
        error = "files is not a list";
        return false;
    }
    if (array.size() > MaxFiles) {
        error = "too many files";
        return false;
    }

    out.clear();
    out.reserve(array.size());
    for (const Json& item : array) {
        if (!item.is_object()) {
            error = "file entry is not an object";
            return false;
        }

        ManifestFile file{};
        file.name = item.value("name", std::string{});
        file.sha256 = Lowercase(item.value("sha256", std::string{}));
        file.size = item.value("size", u64{0});

        if (!IsValidPath(file.name)) {
            error = "unusable file name in manifest";
            return false;
        }
        if (!IsHex(file.sha256, DigestLength)) {
            error = "unusable hash for " + file.name;
            return false;
        }
        if (std::ranges::any_of(out, [&file](const ManifestFile& other) {
                return other.name == file.name;
            })) {
            error = "duplicate file " + file.name;
            return false;
        }
        out.push_back(std::move(file));
    }

    std::ranges::sort(out, {}, &ManifestFile::name);
    return true;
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

std::optional<u64> ParseTitleId(std::string_view text) {
    if (!IsHex(text, 16)) {
        return std::nullopt;
    }
    u64 value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (result.ec != std::errc{}) {
        return std::nullopt;
    }
    return value;
}

Json FilesToJson(const std::vector<ManifestFile>& files) {
    Json array = Json::array();
    for (const ManifestFile& file : files) {
        array.push_back(Json{{"name", file.name}, {"sha256", file.sha256}, {"size", file.size}});
    }
    return array;
}
}

const ManifestFile* Manifest::Find(std::string_view name) const {
    const auto it = std::ranges::find(files, name, &ManifestFile::name);
    return it == files.end() ? nullptr : &*it;
}

std::string SerializeManifest(const Manifest& manifest) {
    const Json json{
        {"format_version", FormatVersion},
        {"version", manifest.version},
        {"last_writer_device_id", manifest.last_writer_device_id},
        {"last_played_utc", manifest.last_played_utc},
        {"files", FilesToJson(manifest.files)},
    };
    return json.dump(2);
}

std::optional<Manifest> ParseManifest(std::string_view text, std::string& error) {
    const Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error = "unreadable manifest";
        return std::nullopt;
    }
    if (parsed.value("format_version", s64{0}) != FormatVersion) {
        error = "manifest format is newer than this build";
        return std::nullopt;
    }

    Manifest manifest{};
    manifest.version = parsed.value("version", u64{0});
    manifest.last_writer_device_id = parsed.value("last_writer_device_id", std::string{});
    manifest.last_played_utc = parsed.value("last_played_utc", s64{0});

    const auto files = parsed.find("files");
    if (files != parsed.end() && !ParseFiles(*files, manifest.files, error)) {
        return std::nullopt;
    }
    return manifest;
}

std::optional<Manifest> LoadManifest(const fs::path& path, std::string& error) {
    const auto data = ReadLocalFile(path);
    if (!data) {
        error = "cannot read " + path.string();
        return std::nullopt;
    }
    return ParseManifest(std::string_view{reinterpret_cast<const char*>(data->data()), data->size()},
                         error);
}

std::string SerializeProfile(const Profile& profile) {
    Json blacklist = Json::array();
    for (const std::string& title : profile.blacklist) {
        blacklist.push_back(title);
    }

    const Json json{
        {"format_version", FormatVersion},
        {"profile_id", profile.profile_id},
        {"name", profile.name},
        {"shared", profile.shared},
        {"account_uuid", profile.account_uuid},
        {"creator_device_id", profile.creator_device_id},
        {"timezone", profile.timezone},
        {"blacklist", blacklist},
    };
    return json.dump(2);
}

std::optional<Profile> ParseProfile(std::string_view text, std::string& error) {
    const Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error = "unreadable profile";
        return std::nullopt;
    }
    if (parsed.value("format_version", s64{0}) != FormatVersion) {
        error = "profile format is newer than this build";
        return std::nullopt;
    }

    Profile profile{};
    profile.profile_id = parsed.value("profile_id", std::string{});
    profile.name = parsed.value("name", std::string{});
    profile.shared = parsed.value("shared", false);
    profile.account_uuid = Lowercase(parsed.value("account_uuid", std::string{}));
    profile.creator_device_id = parsed.value("creator_device_id", std::string{});
    profile.timezone = parsed.value("timezone", std::string{});

    if (!IsSafeId(profile.profile_id)) {
        error = "profile_id is missing or unusable";
        return std::nullopt;
    }
    if (profile.name.empty()) {
        error = "profile name is empty";
        return std::nullopt;
    }

    const auto blacklist = parsed.find("blacklist");
    if (blacklist != parsed.end()) {
        if (!blacklist->is_array()) {
            error = "blacklist is not a list";
            return std::nullopt;
        }
        for (const Json& item : *blacklist) {
            const std::string title = item.get<std::string>();
            const auto parsed_title = ParseTitleId(title);
            if (!parsed_title) {
                error = "blacklist holds something that is not a title ID";
                return std::nullopt;
            }
            profile.blacklist.push_back(FormatTitleId(*parsed_title));
        }
    }
    return profile;
}

std::string SerializeState(const SyncState& state) {
    const Json json{
        {"format_version", FormatVersion},
        {"profile_id", state.profile_id},
        {"title_id", FormatTitleId(state.title_id)},
        {"cloud_version", state.cloud_version},
        {"files", FilesToJson(state.files)},
    };
    return json.dump(2);
}

std::optional<SyncState> ParseState(std::string_view text, std::string& error) {
    const Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error = "unreadable sync state";
        return std::nullopt;
    }
    if (parsed.value("format_version", s64{0}) != FormatVersion) {
        error = "sync state format is newer than this build";
        return std::nullopt;
    }

    SyncState state{};
    state.profile_id = parsed.value("profile_id", std::string{});
    const auto title = ParseTitleId(parsed.value("title_id", std::string{}));
    if (!title) {
        error = "sync state has no usable title ID";
        return std::nullopt;
    }
    state.title_id = *title;
    state.cloud_version = parsed.value("cloud_version", u64{0});

    const auto files = parsed.find("files");
    if (files != parsed.end() && !ParseFiles(*files, state.files, error)) {
        return std::nullopt;
    }
    return state;
}

std::optional<SyncState> LoadState(const fs::path& path, std::string& error) {
    const auto data = ReadLocalFile(path);
    if (!data) {
        error = "cannot read " + path.string();
        return std::nullopt;
    }
    return ParseState(std::string_view{reinterpret_cast<const char*>(data->data()), data->size()},
                      error);
}

bool SaveState(const fs::path& path, const SyncState& state) {
    const std::string text = SerializeState(state);
    return WriteLocalFileAtomically(
        path, std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()});
}

std::string FormatTitleId(u64 title_id) {
    return fmt::format("{:016X}", title_id);
}

std::optional<u64> ParseTitleIdString(std::string_view text) {
    return ParseTitleId(text);
}

bool IsBlacklisted(const Profile& profile, u64 title_id) {
    const std::string title = FormatTitleId(title_id);
    return std::ranges::any_of(profile.blacklist,
                               [&title](const std::string& entry) { return entry == title; });
}

}
