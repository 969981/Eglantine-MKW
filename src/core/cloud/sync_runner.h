// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <string>

#include "core/cloud/host.h"
#include "core/cloud/manifest.h"
#include "core/cloud/sync_engine.h"

namespace Core::Cloud {

enum class ConflictChoice {
    KeepLocal,
    KeepCloud,
    KeepBoth,
};


using ConflictPrompt = std::function<ConflictChoice(const Manifest& cloud, const std::string& reason)>;


enum class SyncBias {
    Normal,
    PreferLocal,
    PreferCloud,
};

struct SyncTarget {
    Host* host{};
    std::string profile_id;
    u64 title_id{};
    std::filesystem::path local_dir;
    std::filesystem::path state_path;
    std::string device_id;
    s64 now_utc{};
    ConflictPrompt prompt;

    bool closing{};
    SyncBias bias{SyncBias::Normal};
};

struct SyncResult {
    Decision decision{Decision::UpToDate};
    std::string message;
};



[[nodiscard]] Status RunSync(const SyncTarget& target, const std::filesystem::path& backup_root,
                             SyncResult& result);

}
