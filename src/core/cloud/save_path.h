// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include "common/common_types.h"
#include "common/uuid.h"

namespace Core::Cloud {




[[nodiscard]] std::filesystem::path LocalSaveDirectory(const Common::UUID& user, u64 title_id);

}
