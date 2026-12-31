// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/sync_engine.h"

#include <algorithm>
#include <charconv>
#include <functional>
#include <string>
#include <system_error>
#include <utility>

#include "core/cloud/hashing.h"
#include "core/cloud/local_files.h"

namespace Core::Cloud {

namespace {


constexpr std::string_view SaveSizeFileName = ".yuzu_save_size";

std::string_view Leaf(std::string_view path) {
    const size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool IsLocalOnlyFile(std::string_view path) {
    return Leaf(path) == SaveSizeFileName;
}

std::optional<u64> ParseDecimal(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    u64 value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

Status UploadOrReplace(Host& cloud, std::string_view path, std::span<const u8> data,
                       const Precondition& precondition) {
    Status status = cloud.Upload(path, data, precondition);
    if (status.error == Error::Unsupported) {
        status = cloud.Upload(path, data);
    }
    return status;
}

Status PruneVersions(Host& cloud, u64 title_id, size_t keep) {
    const std::string prefix = "versions/" + FormatTitleId(title_id);
    std::vector<Entry> entries;
    const Status listed = cloud.List(prefix, entries);
    if (!listed) {
        return listed.error == Error::NotFound ? Status::Ok() : listed;
    }

    std::vector<std::pair<u64, std::string>> versions;
    for (const Entry& entry : entries) {
        if (entry.is_dir || entry.path.size() <= prefix.size() + 1) {
            continue;
        }
        const std::string_view relative{entry.path.data() + prefix.size() + 1,
                                        entry.path.size() - prefix.size() - 1};
        const size_t slash = relative.find('/');
        if (slash == std::string_view::npos) {
            continue;
        }
        if (const auto version = ParseDecimal(relative.substr(0, slash)); version) {
            versions.emplace_back(*version, entry.path);
        }
    }

    std::ranges::sort(versions, std::greater<>{});
    for (size_t index = keep; index < versions.size(); ++index) {
        const Status removed = cloud.Delete(versions[index].second);
        if (!removed && removed.error != Error::NotFound) {
            return removed;
        }
    }
    return Status::Ok();
}
}

std::string ManifestPath(u64 title_id) {
    return "saves/" + FormatTitleId(title_id) + "/manifest.json";
}

std::string BlobPath(std::string_view sha256) {
    return "blobs/" + std::string{sha256};
}

std::string VersionManifestPath(u64 title_id, u64 version) {
    return "versions/" + FormatTitleId(title_id) + "/" + std::to_string(version) +
           "/manifest.json";
}

Status ReadCloudManifest(const Host& cloud, u64 title_id, CloudManifest& out) {
    out = {};

    Entry entry{};
    const Status stat = cloud.Stat(ManifestPath(title_id), entry);
    if (!stat) {
        if (stat.error == Error::NotFound) {
            return Status::Ok();
        }
        return stat;
    }

    std::vector<u8> data;
    if (const Status downloaded = cloud.Download(ManifestPath(title_id), data, nullptr);
        !downloaded) {
        return downloaded;
    }

    std::string error;
    const auto manifest = ParseManifest(
        std::string_view{reinterpret_cast<const char*>(data.data()), data.size()}, error);
    if (!manifest) {
        return Status::Fail(Error::Protocol, error);
    }

    out.exists = true;
    out.manifest = *manifest;
    out.revision = entry.revision;
    return Status::Ok();
}

Status ListLocalFiles(const Host& local, std::vector<ManifestFile>& out) {
    out.clear();

    std::vector<Entry> entries;
    if (const Status listed = local.List("", entries); !listed) {
        return listed.error == Error::NotFound ? Status::Ok() : listed;
    }

    for (const Entry& entry : entries) {
        if (entry.is_dir || IsLocalOnlyFile(entry.path)) {
            continue;
        }

        Entry stat{};
        if (const Status status = local.Stat(entry.path, stat); !status) {
            return status;
        }
        if (!stat.revision) {
            continue;
        }
        out.push_back(ManifestFile{entry.path, *stat.revision, stat.size});
    }

    std::ranges::sort(out, {}, &ManifestFile::name);
    return Status::Ok();
}

bool SameFiles(std::span<const ManifestFile> left, std::span<const ManifestFile> right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (left[index].name != right[index].name || left[index].sha256 != right[index].sha256 ||
            left[index].size != right[index].size) {
            return false;
        }
    }
    return true;
}

Decision Decide(const CloudManifest& cloud, const SyncState* state,
                std::span<const ManifestFile> local, std::string& reason) {
    if (!cloud.exists) {
        if (local.empty()) {
            reason = "nothing saved yet";
            return Decision::UpToDate;
        }
        reason = "first upload";
        return Decision::Push;
    }

    if (local.empty() && state == nullptr) {
        reason = "no local save yet";
        return Decision::Pull;
    }

    const bool cloud_changed = state == nullptr || state->cloud_version != cloud.manifest.version;

    if (state == nullptr) {
        if (SameFiles(local, cloud.manifest.files)) {
            reason = "local save already matches the cloud";
            return Decision::UpToDate;
        }
        reason = "this save was never synced with the profile";
        return Decision::Conflict;
    }

    const bool local_changed = !SameFiles(local, state->files);

    if (!cloud_changed && !local_changed) {
        reason = "already in sync";
        return Decision::UpToDate;
    }
    if (cloud_changed && !local_changed) {
        reason = "cloud is newer";
        return Decision::Pull;
    }
    if (!cloud_changed && local_changed) {
        reason = "local save is newer";
        return Decision::Push;
    }
    if (SameFiles(local, cloud.manifest.files)) {
        reason = "both sides ended up the same";
        return Decision::UpToDate;
    }
    reason = "cloud and local both changed";
    return Decision::Conflict;
}

Status Pull(const Host& cloud, Host& local, const Manifest& manifest) {
    for (const ManifestFile& file : manifest.files) {
        Entry current{};
        const Status stat = local.Stat(file.name, current);
        if (stat && current.revision && *current.revision == file.sha256) {
            continue;
        }

        std::vector<u8> data;
        if (const Status downloaded = cloud.Download(BlobPath(file.sha256), data); !downloaded) {
            return downloaded;
        }
        if (DigestToString(HashBytes(data)) != file.sha256) {
            return Status::Fail(Error::Protocol, "cloud copy of " + file.name + " is damaged");
        }
        if (const Status written = local.Upload(file.name, data); !written) {
            return written;
        }
    }

    std::vector<Entry> entries;
    const Status listed = local.List("", entries);
    if (!listed) {
        return listed.error == Error::NotFound ? Status::Ok() : listed;
    }
    for (const Entry& entry : entries) {
        if (entry.is_dir || IsLocalOnlyFile(entry.path) || manifest.Find(entry.path) != nullptr) {
            continue;
        }
        const Status removed = local.Delete(entry.path);
        if (!removed && removed.error != Error::NotFound) {
            return removed;
        }
    }
    return Status::Ok();
}

Status Push(Host& cloud, Host& local, u64 title_id, const CloudManifest& current,
            std::span<const ManifestFile> local_files, const PushOptions& options,
            Manifest& written) {
    for (const ManifestFile& file : local_files) {
        Entry blob{};
        const Status present = cloud.Stat(BlobPath(file.sha256), blob);
        if (present) {
            continue;
        }
        if (present.error != Error::NotFound) {
            return present;
        }

        std::vector<u8> data;
        if (const Status read = local.Download(file.name, data); !read) {
            return read;
        }
        if (DigestToString(HashBytes(data)) != file.sha256) {
            return Status::Fail(Error::Io, "local file changed while uploading: " + file.name);
        }

        Precondition absent{};
        absent.kind = Precondition::Kind::Absent;
        const Status uploaded = UploadOrReplace(cloud, BlobPath(file.sha256), data, absent);

        if (!uploaded && uploaded.error != Error::PreconditionFailed) {
            return uploaded;
        }
    }

    if (current.exists && current.manifest.version > 0) {
        const std::string archived = SerializeManifest(current.manifest);
        Precondition absent{};
        absent.kind = Precondition::Kind::Absent;
        const Status saved = UploadOrReplace(
            cloud, VersionManifestPath(title_id, current.manifest.version),
            std::span<const u8>{reinterpret_cast<const u8*>(archived.data()), archived.size()},
            absent);
        if (!saved && saved.error != Error::PreconditionFailed) {
            return saved;
        }
    }

    Manifest next{};
    next.version = current.exists ? current.manifest.version + 1 : 1;
    next.last_writer_device_id = options.device_id;
    next.last_played_utc = options.last_played_utc;
    next.files.assign(local_files.begin(), local_files.end());

    const std::string text = SerializeManifest(next);
    Precondition write{};
    if (current.exists && current.revision && cloud.SupportsPreconditions()) {
        write.kind = Precondition::Kind::Match;
        write.revision = *current.revision;
    }
    const Status saved = cloud.Upload(
        ManifestPath(title_id), std::span<const u8>{reinterpret_cast<const u8*>(text.data()),
                                                    text.size()},
        write);
    if (!saved) {
        return saved;
    }


    if (const Status pruned = PruneVersions(cloud, title_id, options.keep_versions); !pruned) {
        return pruned;
    }

    written = std::move(next);
    return Status::Ok();
}

Status BackupLocal(const Host& local, const std::filesystem::path& destination) {
    std::vector<Entry> entries;
    const Status listed = local.List("", entries);
    if (!listed) {
        return listed.error == Error::NotFound ? Status::Ok() : listed;
    }

    for (const Entry& entry : entries) {
        if (entry.is_dir) {
            continue;
        }
        std::vector<u8> data;
        if (const Status read = local.Download(entry.path, data); !read) {
            return read;
        }
        if (!WriteLocalFileAtomically(destination / entry.path, data)) {
            return Status::Fail(Error::Io, "cannot back up " + entry.path);
        }
    }
    return Status::Ok();
}

}
