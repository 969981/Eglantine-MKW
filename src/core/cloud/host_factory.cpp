// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/host_factory.h"

#include <system_error>

#include "core/cloud/local_host.h"
#include "core/cloud/rclone_host.h"
#include "core/cloud/sftp_host.h"
#include "core/cloud/webdav_host.h"

namespace Core::Cloud {

namespace fs = std::filesystem;

bool ProviderIsAvailable(ProviderKind kind) {
    switch (kind) {
    case ProviderKind::Folder:
    case ProviderKind::Rclone:
    case ProviderKind::Webdav:
        return true;
    case ProviderKind::Sftp:
#ifdef HAS_LIBSSH2
        return true;
#else
        return false;
#endif
    case ProviderKind::Ftp:
    case ProviderKind::Smb:
        return false;
    }
    return false;
}

Status OpenHost(const ProviderConfig& config, const fs::path& known_hosts, OpenedHost& out,
                std::string& error) {
    out = {};

    switch (config.kind) {
    case ProviderKind::Folder: {
        std::error_code ec;
        if (config.path.empty() || !fs::is_directory(fs::path{config.path}, ec)) {
            error = "that folder does not exist";
            return Status::Fail(Error::NotFound, error);
        }
        out.host = std::make_unique<LocalHost>(fs::path{config.path});
        return Status::Ok();
    }
    case ProviderKind::Rclone: {
        RcloneConfig rclone{};
        rclone.remote = config.path;
        out.host = std::make_unique<RcloneHost>(std::move(rclone));
        return Status::Ok();
    }
    case ProviderKind::Sftp: {
#ifdef HAS_LIBSSH2
        std::unique_ptr<SftpHost> sftp = SftpHost::Connect(config, known_hosts, error);
        if (!sftp) {
            return Status::Fail(Error::Network, error);
        }
        out.host = std::move(sftp);
        return Status::Ok();
#else
        error = "this build has no SFTP support";
        return Status::Fail(Error::Unsupported, error);
#endif
    }
    case ProviderKind::Webdav: {
        std::unique_ptr<WebdavHost> host = WebdavHost::Create(config, error);
        if (!host) {
            return Status::Fail(Error::Protocol, error);
        }
        out.host = std::move(host);
        return Status::Ok();
    }
    case ProviderKind::Ftp:
    case ProviderKind::Smb:
        error = std::string{ProviderDisplayName(config.kind)} + " is not wired yet";
        return Status::Fail(Error::Unsupported, error);
    }
    error = "unknown provider";
    return Status::Fail(Error::Unsupported, error);
}

}
