// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/sync_runner.h"

#include <chrono>
#include <system_error>

#include "core/cloud/local_host.h"

namespace Core::Cloud {

namespace fs = std::filesystem;

namespace {
void RememberState(const SyncTarget& target, u64 version, const std::vector<ManifestFile>& files) {
    SyncState state{};
    state.profile_id = target.profile_id;
    state.title_id = target.title_id;
    state.cloud_version = version;
    state.files = files;
    SaveState(target.state_path, state);
}

Status PushLocal(const SyncTarget& target, LocalHost& local, const CloudManifest& cloud,
                 const std::vector<ManifestFile>& files, SyncResult& result) {
    PushOptions options{};
    options.device_id = target.device_id;
    options.last_played_utc = target.now_utc;

    Manifest written{};
    const Status pushed =
        Push(*target.host, local, target.title_id, cloud, files, options, written);
    if (!pushed) {
        return pushed;
    }

    RememberState(target, written.version, written.files);
    result.decision = Decision::Push;
    result.message = "uploaded";
    return Status::Ok();
}
}

Status RunSync(const SyncTarget& target, const fs::path& backup_root, SyncResult& result) {
    std::error_code ec;
    fs::create_directories(target.local_dir, ec);
    LocalHost local{target.local_dir};

    CloudManifest cloud{};
    if (const Status read = ReadCloudManifest(*target.host, target.title_id, cloud); !read) {
        return read;
    }

    std::vector<ManifestFile> files;
    if (const Status listed = ListLocalFiles(local, files); !listed) {
        return listed;
    }

    std::optional<SyncState> state;
    if (fs::exists(target.state_path)) {
        std::string error;
        state = LoadState(target.state_path, error);
    }

    std::string reason;
    Decision decision = Decide(cloud, state ? &*state : nullptr, files, reason);

    if (target.bias == SyncBias::PreferLocal &&
        (decision == Decision::Pull || decision == Decision::Conflict)) {
        decision = Decision::Push;
    } else if (target.bias == SyncBias::PreferCloud && decision == Decision::Conflict) {
        decision = cloud.exists ? Decision::Pull : Decision::Push;
    }

    if (target.closing && decision == Decision::Pull && target.bias == SyncBias::Normal) {

        decision = cloud.exists && !SameFiles(files, cloud.manifest.files) ? Decision::Conflict
                                                                         : Decision::UpToDate;
    }

    switch (decision) {
    case Decision::UpToDate:
        if (cloud.exists) {
            RememberState(target, cloud.manifest.version, cloud.manifest.files);
        }
        result = {decision, reason};
        return Status::Ok();

    case Decision::Pull: {
        if (const Status pulled = Pull(*target.host, local, cloud.manifest); !pulled) {
            return pulled;
        }
        RememberState(target, cloud.manifest.version, cloud.manifest.files);
        result = {decision, "downloaded"};
        return Status::Ok();
    }

    case Decision::Push:
        return PushLocal(target, local, cloud, files, result);

    case Decision::Conflict:
        break;
    }

    const ConflictChoice choice = target.prompt != nullptr
                                      ? target.prompt(cloud.manifest, reason)
                                      : ConflictChoice::KeepBoth;
    if (choice == ConflictChoice::KeepLocal) {
        return PushLocal(target, local, cloud, files, result);
    }


    const fs::path backup =
        backup_root / FormatTitleId(target.title_id) /
        std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    if (const Status saved = BackupLocal(local, backup); !saved) {
        return saved;
    }
    if (const Status pulled = Pull(*target.host, local, cloud.manifest); !pulled) {
        return pulled;
    }
    RememberState(target, cloud.manifest.version, cloud.manifest.files);
    result = {Decision::Conflict, "kept the local copy at " + backup.string()};
    return Status::Ok();
}

}
