// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from https://github.com/zortos293/Lichii/pull/4396

#pragma once

#include <cstddef>
#include <span>

#include "common/common_types.h"

namespace VideoCommon {

std::size_t MarkSharedFunctionsDontInline(std::span<u32> words, std::size_t min_instructions = 32,
                                          std::size_t min_calls = 2);

}
