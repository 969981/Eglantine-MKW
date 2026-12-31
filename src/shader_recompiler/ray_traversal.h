// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "common/common_types.h"

namespace Shader {

namespace RayTraversalMode {
inline constexpr u32 TestTriangle{0x300};
inline constexpr u32 FetchTriangle{0x500};
inline constexpr u32 Trace{0xe00};
}

namespace RayTraversalWord {
inline constexpr u32 Flags{0};
inline constexpr u32 Origin{4};
inline constexpr u32 Direction{8};
inline constexpr u32 Root{12};
inline constexpr u32 Triangle{16};
inline constexpr u32 Hit{20};
inline constexpr u32 Instance{24};
inline constexpr u32 StatusWord{28};
inline constexpr u32 Vertices{32};
inline constexpr u32 Start{44};
inline constexpr u32 CandidateDistance{45};
inline constexpr u32 ActiveSite{46};
inline constexpr u32 Count{47};
}

inline constexpr u32 RayTraversalTriangleBytes{36};
inline constexpr u64 RayTraversalRootAddressMask{(1ULL << 48) - 1};

namespace RayTraversalTable {
inline constexpr u32 MaxBindings = 32;
inline constexpr u32 Offset = 0xD00;
inline constexpr u32 EntryBytes = 16;
}

[[nodiscard]] constexpr std::optional<u32> RayTraversalStoreWord(u32 address) noexcept {
    switch (address) {
    case 0x0:
        return RayTraversalWord::Flags;
    case 0x40:
        return RayTraversalWord::Origin;
    case 0x50:
        return RayTraversalWord::Direction;
    case 0x200:
        return RayTraversalWord::Root;
    case 0x280:
        return RayTraversalWord::Triangle;
    default:
        return std::nullopt;
    }
}

[[nodiscard]] constexpr bool IsRayTraversalStateStore(u32 address) noexcept {
    return address == 0x80 || address == 0x100 || address == 0x180 || address == 0x190;
}

[[nodiscard]] constexpr std::optional<u32> RayTraversalLoadWord(u32 address) noexcept {
    switch (address) {
    case 0x300:
        return RayTraversalWord::Hit;
    case 0x320:
        return RayTraversalWord::Instance;
    case 0x380:
        return RayTraversalWord::StatusWord;
    case 0x340:
        return RayTraversalWord::Vertices;
    case 0x350:
        return RayTraversalWord::Vertices + 4;
    case 0x360:
        return RayTraversalWord::Vertices + 8;
    default:
        return std::nullopt;
    }
}

[[nodiscard]] constexpr bool IsRayTraversalStateLoad(u32 address) noexcept {
    return address == 0x3c0 || address == 0x3d0;
}

}
