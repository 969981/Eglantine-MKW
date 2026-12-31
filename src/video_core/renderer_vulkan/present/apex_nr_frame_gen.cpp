// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_vulkan/present/apex_nr_frame_gen.h"

#include <algorithm>
#include <array>
#include <vector>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/present/pass_recorder.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {

VkImageMemoryBarrier MakeImageBarrier(VkImage image, VkImageAspectFlags aspect,
                                      VkImageLayout old_layout, VkImageLayout new_layout,
                                      VkAccessFlags src_access, VkAccessFlags dst_access) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
}

VkImageCopy MakeCopy(VkExtent2D extent) {
    return VkImageCopy{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffset = {0, 0, 0},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffset = {0, 0, 0},
        .extent = {extent.width, extent.height, 1},
    };
}

VkImageBlit MakeBlit(VkExtent2D extent) {
    return VkImageBlit{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{0, 0, 0}, {static_cast<s32>(extent.width), static_cast<s32>(extent.height), 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffsets = {{0, 0, 0}, {static_cast<s32>(extent.width), static_cast<s32>(extent.height), 1}},
    };
}

VkFormat InternalFormat(VkFormat format) {
    if (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB) {
        return VK_FORMAT_B8G8R8A8_UNORM;
    }
    if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
        format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) {
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

void CopyOrBlit(vk::CommandBuffer cmdbuf, VkImage source, VkFormat source_format,
                VkImageLayout source_layout, VkImage destination, VkFormat destination_format,
                VkImageLayout destination_layout, VkExtent2D extent) {
    if (source_format == destination_format) {
        const VkImageCopy region = MakeCopy(extent);
        cmdbuf.CopyImage(source, source_layout, destination, destination_layout, region);
    } else {
        const VkImageBlit region = MakeBlit(extent);
        cmdbuf.BlitImage(source, source_layout, destination, destination_layout, region,
                         VK_FILTER_NEAREST);
    }
}

}

ApexNrFrameGen::ApexNrFrameGen(const Device& device, MemoryAllocator& memory_allocator_,
                               Scheduler& scheduler_, VkExtent2D extent_, VkFormat format_)
    : owned_recorder{std::make_unique<PassRecorder>(scheduler_)},
      recorder{*owned_recorder}, scheduler{&scheduler_}, memory_allocator{memory_allocator_},
      extent{extent_}, format{format_} {
    Initialize(device);
}

ApexNrFrameGen::ApexNrFrameGen(const Device& device, MemoryAllocator& memory_allocator_,
                               vk::CommandBuffer cmdbuf, VkExtent2D extent_, VkFormat format_)
    : owned_recorder{std::make_unique<PassRecorder>(PassRecorder::ReplayHooks{})},
      recorder{*owned_recorder}, current_cmdbuf{cmdbuf}, memory_allocator{memory_allocator_},
      extent{extent_}, format{format_} {
    recorder.Bind(cmdbuf, 0, nullptr);
    Initialize(device);
}

void ApexNrFrameGen::Initialize(const Device& device) {
    auto& provider = VideoCore::FrameGen::ApexNr::Provider::Instance();
    const auto provider_dir = VideoCore::FrameGen::ApexNr::FindProviderDirectory();
    const auto cache_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "apex-nr";
    if (!provider.Initialize(device.GetInstance(), device.GetPhysical(), *device.GetLogical(),
                             device.GetDispatchLoader().vkGetInstanceProcAddr,
                             device.GetDispatchLoader().vkGetDeviceProcAddr, provider_dir,
                             cache_dir)) {
        valid = false;
        return;
    }
    max_generations = std::min<size_t>(provider.MaxGeneratedFrames(), outputs.size());
    image_format = InternalFormat(format);
    flow.emplace(device, memory_allocator, extent, image_format, true);
    backbuffer = CreateColorImage(device, extent, image_format);
    depth = CreateDepthImage(device, extent);
    for (size_t i = 0; i < max_generations; ++i) {
        outputs[i] = CreateColorImage(device, extent, image_format);
    }
    recorder.RequestOutsideRenderPassOperationContext();
    recorder.Record([this](vk::CommandBuffer cmdbuf) {
        std::vector<VkImageMemoryBarrier> barriers;
        barriers.reserve(max_generations + 1);
        barriers.push_back(MakeImageBarrier(*depth.image, depth.aspect, VK_IMAGE_LAYOUT_UNDEFINED,
                                            VK_IMAGE_LAYOUT_GENERAL, 0,
                                            VK_ACCESS_MEMORY_WRITE_BIT));
        for (size_t i = 0; i < max_generations; ++i) {
            barriers.push_back(MakeImageBarrier(*outputs[i].image, outputs[i].aspect,
                                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                                0, VK_ACCESS_MEMORY_WRITE_BIT));
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {}, barriers);
        const VkClearDepthStencilValue clear{
            .depth = 1.0f,
            .stencil = 0,
        };
        const std::array<VkImageSubresourceRange, 1> clear_range{
            VkImageSubresourceRange{depth.aspect, 0, 1, 0, 1}};
        cmdbuf.ClearDepthStencilImage(*depth.image, clear, clear_range);
        cmdbuf.PipelineBarrier(
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {},
            MakeImageBarrier(*depth.image, depth.aspect, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT,
                             VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));
    });
    if (!recorder.IsReplay()) {
        recorder.Finish();
    }
    recorder.RequestOutsideRenderPassOperationContext();
    recorder.Record([this](vk::CommandBuffer cmdbuf) {
        feature = VideoCore::FrameGen::ApexNr::Provider::Instance().CreateFeature(
            *cmdbuf, extent, image_format, extent, false);
    });
    if (!recorder.IsReplay()) {
        recorder.Finish();
    }
    if (feature == nullptr) {
        LOG_WARNING(Render_Vulkan, "Apex NR could not create its frame generation feature");
        valid = false;
        return;
    }
    valid = max_generations > 0;
}

ApexNrFrameGen::~ApexNrFrameGen() {
    if (feature != nullptr) {
        VideoCore::FrameGen::ApexNr::Provider::Instance().DestroyFeature(feature);
        feature = nullptr;
    }
}

ApexNrFrameGen::OwnedImage ApexNrFrameGen::CreateColorImage(const Device& device,
                                                             VkExtent2D image_extent,
                                                             VkFormat format_) {
    OwnedImage result;
    result.image = CreateWrappedImage(memory_allocator, image_extent, format_,
                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    result.view = CreateWrappedImageView(device, result.image, format_);
    result.extent = image_extent;
    result.format = format_;
    result.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    return result;
}

ApexNrFrameGen::OwnedImage ApexNrFrameGen::CreateDepthImage(const Device& device,
                                                             VkExtent2D image_extent) {
    OwnedImage result;
    const VkImageCreateInfo image_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .extent = {.width = image_extent.width, .height = image_extent.height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    result.image = memory_allocator.CreateImage(image_info);
    result.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *result.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .components{},
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    });
    result.extent = image_extent;
    result.format = VK_FORMAT_D32_SFLOAT;
    result.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    return result;
}

void ApexNrFrameGen::Process(const Device& device, const Frame& frame, u64 frame_count,
                             bool generate, size_t generations) {
    if (!valid || !flow) {
        return;
    }
    if (scheduler != nullptr) {
        flow->Process(device, *scheduler, *frame.image, *frame.storage_view, frame_count);
    } else {
        flow->RecordProcess(device, current_cmdbuf, *frame.image, frame_count);
    }
    if (!generate || generations == 0) {
        pending_reset = true;
        return;
    }
    generations = std::min(generations, max_generations);
    if (generations == 0) {
        pending_reset = true;
        return;
    }
    const bool reset = pending_reset;
    pending_reset = false;
    const VkImage source = *frame.image;
    const VkFormat source_format = frame.format;
    const OwnedImage* output_ptr = outputs.data();
    const OwnedImage* backbuffer_ptr = &backbuffer;
    const OwnedImage* depth_ptr = &depth;
    Fsr3FrameGen* flow_ptr = &*flow;
    const VkExtent2D image_extent = extent;
    recorder.RequestOutsideRenderPassOperationContext();
    recorder.Record([this, source, source_format, generations, reset, output_ptr,
                      backbuffer_ptr, depth_ptr, flow_ptr,
                      image_extent](vk::CommandBuffer cmdbuf) {
        const std::array<VkImageMemoryBarrier, 2> copy_start{
            MakeImageBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                             VK_ACCESS_TRANSFER_READ_BIT),
            MakeImageBarrier(*backbuffer_ptr->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, copy_start);
        CopyOrBlit(cmdbuf, source, source_format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   *backbuffer_ptr->image, image_format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   image_extent);
        const std::array<VkImageMemoryBarrier, 4> evaluate_start{
            MakeImageBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
            MakeImageBarrier(*backbuffer_ptr->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
            MakeImageBarrier(*depth_ptr->image, depth_ptr->aspect, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                             VK_ACCESS_TRANSFER_WRITE_BIT),
            MakeImageBarrier(flow_ptr->MotionImage(), VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {}, evaluate_start);
        const auto back_resource = backbuffer_ptr->Resource();
        const auto depth_resource = depth_ptr->Resource();
        const VideoCore::FrameGen::ApexNr::ImageResource motion_resource{
            .image = flow_ptr->MotionImage(),
            .view = flow_ptr->MotionView(),
            .format = VK_FORMAT_R16G16_SFLOAT,
            .extent = flow_ptr->MotionExtent(),
            .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        };
        if (feature != nullptr) {
            for (size_t generation = 0; generation < generations; ++generation) {
                if (!VideoCore::FrameGen::ApexNr::Provider::Instance().Evaluate(
                        *cmdbuf, *feature, back_resource, depth_resource, motion_resource,
                        output_ptr[generation].Resource(), image_extent,
                        static_cast<u32>(generations), static_cast<u32>(generation + 1), reset,
                        false)) {
                    if (!logged_failure) {
                        logged_failure = true;
                        LOG_WARNING(Render_Vulkan, "Apex NR frame generation evaluation failed");
                    }
                    break;
                }
            }
        }
        const std::array<VkImageMemoryBarrier, 3> evaluate_end{
            MakeImageBarrier(*backbuffer_ptr->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT),
            MakeImageBarrier(*depth_ptr->image, depth_ptr->aspect,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT),
            MakeImageBarrier(flow_ptr->MotionImage(), VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {}, evaluate_end);
    });
}

void ApexNrFrameGen::GenerateInto(const Device& device, const Frame& destination,
                                  size_t generation) {
    (void)device;
    if (!valid || generation >= max_generations) {
        return;
    }
    const VkImage source = *outputs[generation].image;
    const VkImage target = *destination.image;
    const VkFormat target_format = destination.format;
    const VkExtent2D image_extent = extent;
    recorder.RequestOutsideRenderPassOperationContext();
    recorder.Record([source, target, target_format, image_extent, this](vk::CommandBuffer cmdbuf) {
        const std::array<VkImageMemoryBarrier, 2> start{
            MakeImageBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                             VK_ACCESS_TRANSFER_READ_BIT),
            MakeImageBarrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, start);
        CopyOrBlit(cmdbuf, source, image_format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   target_format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, image_extent);
        const std::array<VkImageMemoryBarrier, 2> end{
            MakeImageBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
            MakeImageBarrier(target, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {}, end);
    });
}

void ApexNrFrameGen::RecordProcess(const Device& device, vk::CommandBuffer cmdbuf,
                                   const Frame& frame, u64 frame_count, bool generate,
                                   size_t generations) {
    if (!valid || !flow) {
        return;
    }
    recorder.Bind(cmdbuf, 0, nullptr);
    current_cmdbuf = cmdbuf;
    Process(device, frame, frame_count, generate, generations);
}

void ApexNrFrameGen::RecordGenerateInto(const Device& device, vk::CommandBuffer cmdbuf,
                                        const Frame& destination, size_t generation) {
    if (!valid || generation >= max_generations) {
        return;
    }
    recorder.Bind(cmdbuf, 0, nullptr);
    GenerateInto(device, destination, generation);
}

}
