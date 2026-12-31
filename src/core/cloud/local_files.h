// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Core::Cloud {

[[nodiscard]] std::optional<std::vector<u8>> ReadLocalFile(const std::filesystem::path& path);


[[nodiscard]] bool WriteLocalFileAtomically(const std::filesystem::path& path,
                                            std::span<const u8> data);


[[nodiscard]] bool IsLocalTempName(std::string_view name);

}
