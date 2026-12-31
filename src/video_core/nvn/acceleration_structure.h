// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <optional>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/nvn/record.h"

namespace VideoCommon::Nvn {

enum class AccelerationInputType : u32 {
    Triangles = 1,
    Instances = 3,
};

struct GuestAccelerationInput {
    u32 type;
    u32 pad_04;
    u64 address;
    u32 count;
    u32 format;
    u32 stride;
    u32 pad_1c;
    u64 index_address;
    u32 index_count;
    u32 index_type;
    u32 pad_30;
    u32 flags;
    u64 transform_address;
};
static_assert(sizeof(GuestAccelerationInput) == 0x40);

struct GuestAccelerationBuild {
    u32 flags;
    u32 mode;
    u64 inputs;
    u32 input_count;
    u32 pad_14;
    u64 source;
    u64 result;
    u64 result_size;
    u64 scratch;
    u64 scratch_size;
};
static_assert(sizeof(GuestAccelerationBuild) == 0x40);

struct GuestAccelerationCounter {
    u32 type;
    u32 pad_04;
    u64 address;
};
static_assert(sizeof(GuestAccelerationCounter) == 0x10);

inline constexpr u32 AccelerationCounterCompactedSize = 0;
inline constexpr u32 MaxAccelerationInputs = 1024;
inline constexpr u32 MaxAccelerationBuilds = 4096;
inline constexpr u32 MaxAccelerationPrimitives = 1u << 28;

inline constexpr u64 AccelerationHeaderBytes = 0x180;
inline constexpr u64 AccelerationInstanceBytes = 0x40;
inline constexpr u64 AccelerationGeometryBytes = 0x10;
inline constexpr u64 AccelerationBlockBytes = 0x80;
inline constexpr u32 AccelerationBlockTriangles = 3;
inline constexpr u64 AccelerationTriangleBytes = 36;
inline constexpr u64 AccelerationSizeAlignment = 0x100;

inline constexpr u32 AccelerationRootOffset = 0x0;
inline constexpr u32 AccelerationBlocksOffset = 0x10;
inline constexpr u32 AccelerationSecondRootOffset = 0x20;
inline constexpr u32 AccelerationGeometryTableOffset = 0xb0;
inline constexpr u32 AccelerationPrimitiveMapOffset = 0xb8;

[[nodiscard]] constexpr u32 AccelerationTriangleCount(const AccelerationInput& input) noexcept {
    if (input.type != static_cast<u32>(AccelerationInputType::Triangles)) {
        return 0;
    }
    return (input.indices != 0 ? input.index_count : input.count) / 3;
}

[[nodiscard]] constexpr u32 AccelerationVertexBytes(u32 format) noexcept {
    switch (format) {
    case 0x11:
    case 0x12:
    case 0x13:
    case 0x25:
    case 0x26:
    case 0x3d:
        return 4;
    case 0x1d:
    case 0x1e:
    case 0x1f:
    case 0x29:
    case 0x2a:
    case 0x2b:
        return 6;
    case 0x16:
        return 8;
    case 0x22:
    case 0x2e:
        return 12;
    default:
        return 0;
    }
}

struct TriangleStructureLayout {
    u64 geometry_table;
    u64 primitive_map;
    u64 blocks;
    u64 size;
};

[[nodiscard]] constexpr TriangleStructureLayout MakeTriangleStructureLayout(
    u32 geometries, u64 triangles) noexcept {
    TriangleStructureLayout layout{};
    layout.geometry_table = AccelerationHeaderBytes;
    layout.primitive_map = Common::AlignUp(
        layout.geometry_table + geometries * AccelerationGeometryBytes, 0x40);
    layout.blocks = Common::AlignUp(layout.primitive_map + triangles * sizeof(u32),
                                    AccelerationBlockBytes);
    layout.size = Common::AlignUp(
        layout.blocks + (triangles + AccelerationBlockTriangles - 1) /
                            AccelerationBlockTriangles * AccelerationBlockBytes,
        AccelerationSizeAlignment);
    return layout;
}

[[nodiscard]] constexpr u64 InstanceStructureSize(u64 instances) noexcept {
    return Common::AlignUp(AccelerationHeaderBytes + instances * AccelerationInstanceBytes,
                           AccelerationSizeAlignment);
}

[[nodiscard]] constexpr AccelerationInput MakeAccelerationInput(
    const GuestAccelerationInput& input) noexcept {
    const bool indexed = input.index_address != 0 && input.index_count != 0;
    return {
        .address = input.address,
        .indices = indexed ? input.index_address : 0,
        .transform = input.transform_address,
        .type = input.type,
        .count = input.count,
        .index_count = indexed ? input.index_count : 0,
        .index_type = input.index_type,
        .format = input.format,
        .stride = input.stride,
        .flags = input.flags,
        .pad = 0,
    };
}

template <typename Inputs>
[[nodiscard]] constexpr std::optional<u64> AccelerationStructureSize(const Inputs& inputs) noexcept {
    if (inputs.empty() || inputs.size() > MaxAccelerationInputs) {
        return std::nullopt;
    }
    if (inputs.size() == 1 &&
        inputs[0].type == static_cast<u32>(AccelerationInputType::Instances)) {
        if (inputs[0].count > MaxAccelerationPrimitives) {
            return std::nullopt;
        }
        return InstanceStructureSize(inputs[0].count);
    }
    u64 triangles = 0;
    for (const AccelerationInput& input : inputs) {
        if (input.type != static_cast<u32>(AccelerationInputType::Triangles)) {
            return std::nullopt;
        }
        triangles += AccelerationTriangleCount(input);
    }
    if (triangles > MaxAccelerationPrimitives) {
        return std::nullopt;
    }
    return MakeTriangleStructureLayout(static_cast<u32>(inputs.size()), triangles).size;
}

}
