// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later


#pragma once

#include <array>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan::Nvn::GameDlss {

[[nodiscard]] constexpr bool UsesDlaa(u32 input_width, u32 output_width) noexcept {
    return output_width != 0 && static_cast<f32>(input_width) / static_cast<f32>(output_width) >= 0.99f;
}

struct Image {
    VkImage image{};
    VkImageView view{};
    VkFormat format{};
    VkImageUsageFlags usage{VK_IMAGE_USAGE_SAMPLED_BIT};
    u32 width{};
    u32 height{};
    u32 x{};
    u32 y{};
    u32 rect_width{};
    u32 rect_height{};
};

struct Request {
    Image color;
    Image depth;
    Image motion_vectors;
    Image output;
    Image exposure;
    Image bias;
    u32 viewport{};
    u32 frame_index{};
    f32 jitter[2]{};
    f32 motion_scale[2]{1.0f, 1.0f};
    f32 pre_exposure{1.0f};
    bool dlaa{};
    bool dynamic_resolution{};
    bool reset{};
    bool depth_inverted{};
    bool hdr_color{};
    bool auto_exposure{};
    bool motion_vectors_jittered{};

    [[nodiscard]] constexpr std::array<f32, 2> StreamlineMotionScale() const noexcept {
        const auto axis = [](f32 scale, u32 motion, u32 render) {
            if (motion == render || motion == 0 || render == 0) {
                return scale;
            }
            return scale * static_cast<f32>(motion) / static_cast<f32>(render);
        };
        return {axis(motion_scale[0], motion_vectors.rect_width, color.rect_width),
                axis(motion_scale[1], motion_vectors.rect_height, color.rect_height)};
    }
};

[[nodiscard]] bool Available();

bool Evaluate(VkCommandBuffer cmd, const Request& request);

void FreeViewport(u32 viewport);

}
