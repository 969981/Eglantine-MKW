// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace AudioCore::Sink {

[[nodiscard]] constexpr u32 FramesToQueue(u32 owed, u32 queued, u32 cushion) noexcept {
    const u32 missing = queued < cushion ? cushion - queued : 0;
    return missing > owed ? missing : owed;
}

}
