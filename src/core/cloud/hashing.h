// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

#include "common/common_types.h"

namespace Core::Cloud {


using Digest = std::array<u8, 32>;

[[nodiscard]] Digest HashBytes(std::span<const u8> data);


[[nodiscard]] std::optional<Digest> HashFile(const std::filesystem::path& path);

[[nodiscard]] std::string DigestToString(const Digest& digest);

}
