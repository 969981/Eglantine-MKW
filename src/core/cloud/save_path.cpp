// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/save_path.h"

#include <system_error>

#include <fmt/format.h>

#include "common/fs/path_util.h"

namespace Core::Cloud {

namespace fs = std::filesystem;

fs::path LocalSaveDirectory(const Common::UUID& user, u64 title_id) {
    const fs::path save_root =
        Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) / "user" / "save";


    const fs::path account =
        save_root / "account" / user.RawString() / fmt::format("{:016X}", title_id & ~0xFFULL) / "0";
    std::error_code ec;
    if (fs::is_directory(account, ec)) {
        return account;
    }

    const auto halves = user.AsU128();
    return save_root / "0000000000000000" /
           fmt::format("{:016X}{:016X}", halves[1], halves[0]) / fmt::format("{:016X}", title_id);
}

}
