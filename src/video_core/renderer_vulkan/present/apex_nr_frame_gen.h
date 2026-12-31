// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <optional>

#include "common/common_types.h"
#include "video_core/frame_gen/apex_nr.h"
#include "video_core/renderer_vulkan/present/fsr3_frame_gen.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class PassRecorder;
class Scheduler;
struct Frame;

class ApexNrFrameGen {
public:
    ApexNrFrameGen(const Device& device, MemoryAllocator& memory_allocator, Scheduler& scheduler,
                   VkExtent2D extent, VkFormat format);
    ApexNrFrameGen(const Device& device, MemoryAllocator& memory_allocator,
                   vk::CommandBuffer cmdbuf, VkExtent2D extent, VkFormat format);
    ~ApexNrFrameGen();

    [[nodiscard]] bool IsValid() const {
        return valid;
    }

    [[nodiscard]] size_t MaxGenerations() const {
        return max_generations;
    }

    void Process(const Device& device, const Frame& frame, u64 frame_count, bool generate,
                 size_t generations);

    void GenerateInto(const Device& device, const Frame& destination, size_t generation);

    void RecordProcess(const Device& device, vk::CommandBuffer cmdbuf, const Frame& frame,
                       u64 frame_count, bool generate, size_t generations);

    void RecordGenerateInto(const Device& device, vk::CommandBuffer cmdbuf,
                            const Frame& destination, size_t generation);

private:
    struct OwnedImage {
        vk::Image image;
        vk::ImageView view;
        VkExtent2D extent{};
        VkFormat format{VK_FORMAT_UNDEFINED};
        VkImageAspectFlags aspect{VK_IMAGE_ASPECT_COLOR_BIT};

        [[nodiscard]] VideoCore::FrameGen::ApexNr::ImageResource Resource() const {
            return {.image = *image,
                    .view = *view,
                    .format = format,
                    .extent = extent,
                    .aspect = aspect};
        }
    };

    void Initialize(const Device& device);
    OwnedImage CreateColorImage(const Device& device, VkExtent2D extent, VkFormat format);
    OwnedImage CreateDepthImage(const Device& device, VkExtent2D extent);

    std::unique_ptr<PassRecorder> owned_recorder;
    PassRecorder& recorder;
    Scheduler* scheduler{};
    vk::CommandBuffer current_cmdbuf;
    MemoryAllocator& memory_allocator;
    VkExtent2D extent;
    VkFormat format;
    VkFormat image_format;
    size_t max_generations{};
    bool valid{};
    bool pending_reset{true};
    bool logged_failure{};
    std::optional<Fsr3FrameGen> flow;
    OwnedImage backbuffer;
    OwnedImage depth;
    std::array<OwnedImage, 5> outputs;
    VideoCore::FrameGen::ApexNr::Feature* feature{};
};

}
