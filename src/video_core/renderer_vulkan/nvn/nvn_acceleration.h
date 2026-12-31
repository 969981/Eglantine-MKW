// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "video_core/nvn/acceleration_structure.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
class Device;
}

namespace Vulkan::Nvn {

struct GuestRange {
    VkBuffer buffer{};
    u64 offset{};
    u64 address{};
    u64 pool_serial{};
};

struct UploadSlice {
    VkBuffer buffer{};
    u64 offset{};
    u8* pointer{};
};

struct ResolvedAccelerationInput {
    VideoCommon::Nvn::AccelerationInput input{};
    u64 vertices{};
    u64 indices{};
    u64 transform{};
};

class AccelerationStructures {
public:
    using MakeBuffer = std::function<vk::Buffer(u64 size, VkBufferUsageFlags usage)>;
    using Retire = std::function<void(std::shared_ptr<const void>)>;
    using Upload = std::function<UploadSlice(u64 size, u64 alignment)>;

    AccelerationStructures(const Device& device, MakeBuffer make_buffer, Retire retire);
    ~AccelerationStructures();

    void Build(vk::CommandBuffer cmd, u32 queue, u64 guest, const GuestRange& result, u32 flags,
               std::span<const ResolvedAccelerationInput> inputs, const Upload& upload);
    void Copy(vk::CommandBuffer cmd, u64 source, const GuestRange& source_range, u64 destination,
              const GuestRange& destination_range);
    void Forget(u64 address, u64 size);
    void ForgetPool(u64 pool_serial);

    [[nodiscard]] bool Contains(u64 guest) const {
        return entries.contains(guest);
    }
    [[nodiscard]] u64 TopLevelAddress(u64 guest) const {
        const auto it = entries.find(guest);
        return it != entries.end() && it->second.top_level ? it->second.host->address : 0;
    }
    [[nodiscard]] u64 GuestSize(u64 guest) const {
        const auto it = entries.find(guest);
        return it != entries.end() ? it->second.size : 0;
    }
    [[nodiscard]] u64 Generation() const noexcept {
        return generation;
    }

private:
    struct Buffer {
        vk::Buffer handle;
        u64 size{};
        u64 address{};
    };
    struct Host {
        Buffer storage;
        vk::AccelerationStructure handle;
        u64 address{};
    };
    struct Reference {
        u64 guest;
        std::shared_ptr<const Host> host;
    };
    using References = std::vector<Reference>;
    struct Entry {
        std::shared_ptr<const Host> host;
        std::shared_ptr<const References> references;
        u64 size{};
        u64 pool_serial{};
        bool top_level{};
    };
    struct Arena {
        std::shared_ptr<Buffer> scratch;
        std::shared_ptr<Buffer> inputs;
        std::shared_ptr<Buffer> table;
        std::weak_ptr<const References> table_references;
    };

    [[nodiscard]] Buffer CreateBuffer(u64 size, VkBufferUsageFlags usage) const;
    [[nodiscard]] vk::Pipeline CreatePipeline(std::span<const u32> code,
                                              vk::ShaderModule& module) const;
    void Reserve(std::shared_ptr<Buffer>& buffer, u64 size, VkBufferUsageFlags usage) const;
    [[nodiscard]] std::shared_ptr<const Host> Prepare(
        u64 guest, u64 guest_size, const VkAccelerationStructureBuildSizesInfoKHR& sizes,
        bool top_level, u64 pool_serial);
    void Remove(std::map<u64, Entry>::iterator it);
    [[nodiscard]] std::shared_ptr<const References> CurrentReferences();
    void Dispatch(vk::CommandBuffer cmd, u32 count, const std::function<void(u32)>& push) const;

    const Device& device;
    MakeBuffer make_buffer;
    Retire retire;
    vk::PipelineLayout pipeline_layout;
    vk::ShaderModule triangles_module;
    vk::ShaderModule instances_module;
    vk::Pipeline triangles_pipeline;
    vk::Pipeline instances_pipeline;
    std::map<u64, Entry> entries;
    std::unordered_map<u32, Arena> arenas;
    std::shared_ptr<const References> references;
    u64 generation{1};
};

}
