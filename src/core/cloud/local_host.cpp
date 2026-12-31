// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/local_host.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <system_error>
#include <vector>

#include "core/cloud/hashing.h"
#include "core/cloud/local_files.h"

namespace Core::Cloud {

namespace fs = std::filesystem;

namespace {
constexpr u64 MaxReadSize = 4ULL * 1024 * 1024 * 1024;

#ifdef _WIN32
FILE* OpenExclusive(const fs::path& path) {
    return _wfopen(path.c_str(), L"wbx");
}
#else
FILE* OpenExclusive(const fs::path& path) {
    return std::fopen(path.c_str(), "wbx");
}
#endif

Status WriteExclusive(const fs::path& path, std::span<const u8> data) {
    FILE* file = OpenExclusive(path);
    if (file == nullptr) {
        if (errno == EEXIST) {
            return Status::Fail(Error::PreconditionFailed, "already exists");
        }
        return Status::Fail(Error::Io, std::strerror(errno));
    }
    const size_t written = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);
    if (written != data.size()) {
        std::error_code ignored;
        fs::remove(path, ignored);
        return Status::Fail(Error::Io, "short write");
    }
    return Status::Ok();
}
}

LocalHost::LocalHost(fs::path root_) : root{std::move(root_)} {}

std::string LocalHost::Name() const {
    return "local";
}

fs::path LocalHost::Map(std::string_view path) const {
    return root / fs::path{std::string{path}};
}

Status LocalHost::Stat(std::string_view path, Entry& out) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    const fs::path full = Map(path);
    std::error_code ec;
    const fs::file_status status = fs::status(full, ec);
    if (ec || !fs::exists(status)) {
        return Status::Fail(Error::NotFound, std::string{path});
    }

    out = {};
    out.path = std::string{path};
    out.is_dir = fs::is_directory(status);
    if (out.is_dir) {
        return Status::Ok();
    }
    if (!fs::is_regular_file(status)) {
        return Status::Fail(Error::Protocol, "not a regular file");
    }

    out.size = static_cast<u64>(fs::file_size(full, ec));
    if (ec) {
        return Status::Fail(Error::Io, ec.message());
    }
    const auto digest = HashFile(full);
    if (!digest) {
        return Status::Fail(Error::Io, "cannot read " + std::string{path});
    }
    out.revision = DigestToString(*digest);
    return Status::Ok();
}

Status LocalHost::List(std::string_view prefix, std::vector<Entry>& out) const {
    out.clear();
    if (!prefix.empty() && !IsValidPath(prefix)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    const fs::path start = prefix.empty() ? root : Map(prefix);
    std::error_code ec;
    if (!fs::is_directory(start, ec)) {
        return Status::Fail(Error::NotFound, std::string{prefix});
    }

    for (fs::recursive_directory_iterator it{start, ec}, end; !ec && it != end; it.increment(ec)) {
        const fs::path relative = it->path().lexically_relative(root);
        if (relative.empty()) {
            continue;
        }

        Entry entry{};
        entry.path = relative.generic_string();
        if (IsLocalTempName(relative.filename().string())) {
            continue;
        }

        const fs::file_status status = fs::symlink_status(it->path(), ec);
        if (ec) {
            break;
        }
        entry.is_dir = fs::is_directory(status);
        if (!entry.is_dir && fs::is_regular_file(status)) {
            entry.size = static_cast<u64>(fs::file_size(it->path(), ec));
            if (ec) {
                break;
            }
        }
        out.push_back(std::move(entry));
    }

    if (ec) {
        return Status::Fail(Error::Io, ec.message());
    }
    std::ranges::sort(out, {}, &Entry::path);
    return Status::Ok();
}

Status LocalHost::Download(std::string_view path, std::vector<u8>& out, Entry* meta) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    Entry entry{};
    const Status stat = Stat(path, entry);
    if (!stat) {
        return stat;
    }
    if (entry.is_dir) {
        return Status::Fail(Error::Protocol, "is a directory");
    }
    if (entry.size > MaxReadSize) {
        return Status::Fail(Error::Io, "file too large");
    }

    auto data = ReadLocalFile(Map(path));
    if (!data) {
        return Status::Fail(Error::Io, "cannot read " + std::string{path});
    }
    out = std::move(*data);

    if (meta != nullptr) {
        *meta = std::move(entry);
    }
    return Status::Ok();
}

Status LocalHost::Upload(std::string_view path, std::span<const u8> data,
                         const Precondition& precondition, Entry* out) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    const fs::path target = Map(path);
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
        return Status::Fail(Error::Io, ec.message());
    }

    if (precondition.kind == Precondition::Kind::Match) {
        Entry current{};
        const Status stat = Stat(path, current);
        if (!stat) {
            return stat.error == Error::NotFound
                       ? Status::Fail(Error::PreconditionFailed, "file is gone")
                       : stat;
        }
        if (!current.revision || *current.revision != precondition.revision) {
            return Status::Fail(Error::PreconditionFailed, "revision changed");
        }
    }

    const Status written = precondition.kind == Precondition::Kind::Absent
                               ? WriteExclusive(target, data)
                               : (WriteLocalFileAtomically(target, data)
                                      ? Status::Ok()
                                      : Status::Fail(Error::Io, "cannot write " +
                                                                    std::string{path}));
    if (!written) {
        return written;
    }

    if (out != nullptr) {
        out->path = std::string{path};
        out->is_dir = false;
        out->size = data.size();
        out->revision = DigestToString(HashBytes(data));
    }
    return Status::Ok();
}

Status LocalHost::Delete(std::string_view path) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    std::error_code ec;
    const bool removed = fs::remove(Map(path), ec);
    if (ec) {
        return Status::Fail(Error::Io, ec.message());
    }
    if (!removed) {
        return Status::Fail(Error::NotFound, std::string{path});
    }
    return Status::Ok();
}

}
