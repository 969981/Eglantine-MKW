// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"


namespace Shader {

constexpr u32 BINDLESS_SET = 1;

constexpr u32 BINDLESS_TEXTURE_CAPACITY = 1u << 15;
constexpr u32 BINDLESS_NVN_TEXTURE_CAPACITY = 36u * 1024;
constexpr u32 BINDLESS_SAMPLER_CAPACITY = 1u << 12;

constexpr u32 BINDLESS_SAMPLER_BINDING = 0;

constexpr u32 BINDLESS_EMULATED_TYPE_STRIDE = 8;
constexpr u32 BINDLESS_TYPE_COUNT = static_cast<u32>(TextureType::Buffer);
constexpr u32 BINDLESS_CLASS_COUNT = 3;
constexpr u32 BINDLESS_BINDING_COUNT = 1 + BINDLESS_CLASS_COUNT * BINDLESS_TYPE_COUNT;
constexpr u32 BINDLESS_NVN_IMAGE_COUNT =
    BINDLESS_NVN_TEXTURE_CAPACITY * (BINDLESS_BINDING_COUNT - 1);

[[nodiscard]] constexpr u32 BindlessTextureCapacity(bool nvn) noexcept {
    return nvn ? BINDLESS_NVN_TEXTURE_CAPACITY : BINDLESS_TEXTURE_CAPACITY;
}

[[nodiscard]] constexpr bool BindlessSupportsType(TextureType type) noexcept {
    return static_cast<u32>(type) < BINDLESS_TYPE_COUNT;
}

[[nodiscard]] constexpr u32 BindlessClass(bool is_integer, bool is_depth) noexcept {
    return is_depth ? 2u : (is_integer ? 1u : 0u);
}

[[nodiscard]] constexpr u32 BindlessTextureBinding(TextureType type, u32 klass) noexcept {
    return 1 + static_cast<u32>(type) + klass * BINDLESS_EMULATED_TYPE_STRIDE;
}

[[nodiscard]] constexpr u32 NvnBindlessTextureBinding(TextureType type, u32 klass) noexcept {
    return 1 + static_cast<u32>(type) + klass * BINDLESS_TYPE_COUNT;
}

constexpr u32 BINDLESS_DRIVER_TEXTURE_BASE = 0xf38;
constexpr u32 BINDLESS_DRIVER_SAMPLER_BASE = BINDLESS_DRIVER_TEXTURE_BASE + sizeof(u32);

}
