// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

namespace VideoCore::FrameGen::ApexNr {

struct ImageResource {
    VkImage image{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_UNDEFINED};
    VkExtent2D extent{};
    VkImageAspectFlags aspect{VK_IMAGE_ASPECT_COLOR_BIT};
};

struct Feature;

[[nodiscard]] std::filesystem::path FindProviderDirectory();

class Provider {
public:
    static Provider& Instance();

    bool Initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice vk_device,
                    PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                    PFN_vkGetDeviceProcAddr get_device_proc_addr,
                    const std::filesystem::path& provider_directory,
                    const std::filesystem::path& cache_directory);

    void Shutdown();

    [[nodiscard]] bool IsAvailable() const;
    [[nodiscard]] u32 MaxGeneratedFrames() const;

    Feature* CreateFeature(VkCommandBuffer cmdbuf, VkExtent2D extent, VkFormat format,
                           VkExtent2D render_extent, bool hdr);

    bool Evaluate(VkCommandBuffer cmdbuf, Feature& feature, const ImageResource& backbuffer,
                  const ImageResource& depth, const ImageResource& motion,
                  const ImageResource& output, VkExtent2D render_extent, u32 multi_frame_count,
                  u32 multi_frame_index, bool reset, bool hdr);

    void DestroyFeature(Feature* feature);

private:
    Provider() = default;
    ~Provider();

    bool available{};
    void* device{};
    u32 max_generated{};
};

}
