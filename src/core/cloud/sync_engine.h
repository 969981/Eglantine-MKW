// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "core/cloud/host.h"
#include "core/cloud/manifest.h"

namespace Core::Cloud {


struct CloudManifest {
    bool exists{};
    Manifest manifest{};

    std::optional<std::string> revision{};
};

enum class Decision {
    UpToDate,
    Pull,
    Push,
    Conflict,
};

struct SyncPlan {
    Decision decision{Decision::UpToDate};
    CloudManifest cloud{};
    std::vector<ManifestFile> local{};
    std::string reason{};
};


Status ReadCloudManifest(const Host& cloud, u64 title_id, CloudManifest& out);



Status ListLocalFiles(const Host& local, std::vector<ManifestFile>& out);

[[nodiscard]] bool SameFiles(std::span<const ManifestFile> left,
                             std::span<const ManifestFile> right);



[[nodiscard]] Decision Decide(const CloudManifest& cloud, const SyncState* state,
                              std::span<const ManifestFile> local, std::string& reason);

struct PushOptions {
    std::string device_id{};
    s64 last_played_utc{};

    size_t keep_versions{5};
};


Status Pull(const Host& cloud, Host& local, const Manifest& manifest);




Status Push(Host& cloud, Host& local, u64 title_id, const CloudManifest& current,
            std::span<const ManifestFile> local_files, const PushOptions& options,
            Manifest& written);


Status BackupLocal(const Host& local, const std::filesystem::path& destination);

[[nodiscard]] std::string ManifestPath(u64 title_id);
[[nodiscard]] std::string BlobPath(std::string_view sha256);
[[nodiscard]] std::string VersionManifestPath(u64 title_id, u64 version);

}
