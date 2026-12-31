// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/host_shaders/nvn_acceleration_instances_comp_spv.h"
#include "video_core/host_shaders/nvn_acceleration_triangles_comp_spv.h"
#include "video_core/renderer_vulkan/nvn/nvn_acceleration.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan::Nvn {
namespace {

namespace VC = VideoCommon::Nvn;

constexpr u32 WORKGROUP_SIZE = 64;
constexpr u32 MAX_GROUPS = 65535;
constexpr u64 SCRATCH_ALIGNMENT = 256;
constexpr u64 MIN_BUFFER_SIZE = 64 * 1024;
constexpr u32 INDEX_TYPE_NONE = 3;
constexpr u32 INPUT_OPAQUE = 1;

constexpr VkBufferUsageFlags INPUT_USAGE =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

struct TriangleConstants {
    u64 vertices;
    u64 indices;
    u64 transform;
    u64 host_vertices;
    u64 blocks;
    u64 primitive_map;
    u32 first_primitive;
    u32 first_triangle;
    u32 triangles;
    u32 vertex_count;
    u32 stride;
    u32 format;
    u32 index_type;
    u32 pad;
};
static_assert(sizeof(TriangleConstants) == 80);

struct InstanceConstants {
    u64 source;
    u64 host_instances;
    u64 records;
    u64 table;
    u32 count;
    u32 table_count;
    u32 first;
    u32 pad;
};
static_assert(sizeof(InstanceConstants) == 48);

struct TableEntry {
    u64 guest;
    u64 host;
};

template <typename T>
void Put(std::span<u8> bytes, u64 offset, const T& value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

void Barrier(vk::CommandBuffer cmd, VkPipelineStageFlags src_stages, VkAccessFlags src_access,
             VkPipelineStageFlags dst_stages, VkAccessFlags dst_access) {
    cmd.PipelineBarrier(src_stages, dst_stages, 0,
                        VkMemoryBarrier{
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .pNext = nullptr,
                            .srcAccessMask = src_access,
                            .dstAccessMask = dst_access,
                        });
}

void BarrierBefore(vk::CommandBuffer cmd) {
    Barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

void CopyUpload(vk::CommandBuffer cmd, const UploadSlice& slice, VkBuffer destination, u64 offset,
                u64 size) {
    cmd.CopyBuffer(slice.buffer, destination,
                   VkBufferCopy{.srcOffset = slice.offset, .dstOffset = offset, .size = size});
}

}

AccelerationStructures::AccelerationStructures(const Device& device_, MakeBuffer make_buffer_,
                                               Retire retire_)
    : device{device_}, make_buffer{std::move(make_buffer_)}, retire{std::move(retire_)} {
    const VkPushConstantRange push_range{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(TriangleConstants),
    };
    pipeline_layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 0,
        .pSetLayouts = nullptr,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });
    triangles_pipeline = CreatePipeline(NVN_ACCELERATION_TRIANGLES_COMP_SPV, triangles_module);
    instances_pipeline = CreatePipeline(NVN_ACCELERATION_INSTANCES_COMP_SPV, instances_module);
}

AccelerationStructures::~AccelerationStructures() = default;

vk::Pipeline AccelerationStructures::CreatePipeline(std::span<const u32> code,
                                                    vk::ShaderModule& module) const {
    const vk::Device& logical = device.GetLogical();
    module = logical.CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = static_cast<u32>(code.size_bytes()),
        .pCode = code.data(),
    });
    return logical.CreateComputePipeline(
        VkComputePipelineCreateInfo{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = *pipeline_layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        VK_NULL_HANDLE);
}

AccelerationStructures::Buffer AccelerationStructures::CreateBuffer(
    u64 size, VkBufferUsageFlags usage) const {
    Buffer buffer;
    buffer.handle = make_buffer(size, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    buffer.size = size;
    buffer.address = device.GetLogical().GetBufferDeviceAddress(*buffer.handle);
    return buffer;
}

void AccelerationStructures::Reserve(std::shared_ptr<Buffer>& buffer, u64 size,
                                     VkBufferUsageFlags usage) const {
    if (buffer && buffer->size >= size) {
        return;
    }
    const u64 grown = (std::max)({size, buffer ? buffer->size * 2 : u64{0}, MIN_BUFFER_SIZE});
    auto replacement = std::make_shared<Buffer>(CreateBuffer(grown, usage));
    if (buffer) {
        retire(std::move(buffer));
    }
    buffer = std::move(replacement);
}

void AccelerationStructures::Remove(std::map<u64, Entry>::iterator it) {
    Entry& entry = it->second;
    if (!entry.top_level) {
        references.reset();
    }
    retire(std::move(entry.host));
    if (entry.references) {
        retire(std::move(entry.references));
    }
    entries.erase(it);
    ++generation;
}

void AccelerationStructures::ForgetPool(u64 pool_serial) {
    for (auto it = entries.begin(); it != entries.end();) {
        const auto current = it++;
        if (current->second.pool_serial == pool_serial) {
            Remove(current);
        }
    }
}

void AccelerationStructures::Forget(u64 address, u64 size) {
    auto it = entries.lower_bound(address);
    if (it != entries.begin()) {
        const auto previous = std::prev(it);
        if (previous->first + previous->second.size > address) {
            it = previous;
        }
    }
    while (it != entries.end() && it->first < address + size) {
        const auto current = it++;
        Remove(current);
    }
}

std::shared_ptr<const AccelerationStructures::Host> AccelerationStructures::Prepare(
    u64 guest, u64 guest_size, const VkAccelerationStructureBuildSizesInfoKHR& sizes,
    bool top_level, u64 pool_serial) {
    if (const auto it = entries.find(guest); it != entries.end()) {
        Entry& entry = it->second;
        if (entry.host.use_count() == 1 && entry.pool_serial == pool_serial &&
            entry.top_level == top_level && entry.size == guest_size &&
            entry.host->storage.size >= sizes.accelerationStructureSize) {
            return entry.host;
        }
    }
    auto host = std::make_shared<Host>();
    host->storage = CreateBuffer(sizes.accelerationStructureSize,
                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
    host->handle = device.GetLogical().CreateAccelerationStructureKHR({
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .pNext = nullptr,
        .createFlags = 0,
        .buffer = *host->storage.handle,
        .offset = 0,
        .size = sizes.accelerationStructureSize,
        .type = top_level ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                          : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .deviceAddress = 0,
    });
    host->address = device.GetLogical().GetAccelerationStructureDeviceAddressKHR(*host->handle);
    Forget(guest, guest_size);
    entries.emplace(guest, Entry{.host = host,
                                 .references = nullptr,
                                 .size = guest_size,
                                 .pool_serial = pool_serial,
                                 .top_level = top_level});
    if (!top_level) {
        references.reset();
    }
    ++generation;
    return host;
}

std::shared_ptr<const AccelerationStructures::References>
AccelerationStructures::CurrentReferences() {
    if (!references) {
        auto list = std::make_shared<References>();
        for (const auto& [guest, entry] : entries) {
            if (!entry.top_level) {
                list->push_back({guest, entry.host});
            }
        }
        references = std::move(list);
    }
    return references;
}

void AccelerationStructures::Dispatch(vk::CommandBuffer cmd, u32 count,
                                      const std::function<void(u32)>& push) const {
    for (u32 first = 0; first < count;) {
        const u32 groups =
            (std::min)((count - first + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE, MAX_GROUPS);
        push(first);
        cmd.Dispatch(groups, 1, 1);
        first += (std::min)(groups * WORKGROUP_SIZE, count - first);
    }
}

void AccelerationStructures::Build(vk::CommandBuffer cmd, u32 queue, u64 guest,
                                   const GuestRange& result, u32 flags,
                                   std::span<const ResolvedAccelerationInput> inputs,
                                   const Upload& upload) {
    const bool top_level =
        inputs[0].input.type == static_cast<u32>(VC::AccelerationInputType::Instances);
    Arena& arena = arenas[queue];

    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    std::vector<u32> counts;
    u64 primitives = 0;
    if (top_level) {
        primitives = (std::min)(inputs[0].input.count, VC::MaxAccelerationPrimitives);
        counts.push_back(static_cast<u32>(primitives));
        Reserve(arena.inputs, primitives * sizeof(VkAccelerationStructureInstanceKHR), INPUT_USAGE);
        geometries.push_back({
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
            .pNext = nullptr,
            .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
            .geometry{.instances{
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                .pNext = nullptr,
                .arrayOfPointers = VK_FALSE,
                .data{.deviceAddress = arena.inputs->address},
            }},
            .flags = 0,
        });
    } else {
        for (const ResolvedAccelerationInput& input : inputs) {
            counts.push_back(VC::AccelerationTriangleCount(input.input));
            primitives += counts.back();
        }
        Reserve(arena.inputs, primitives * VC::AccelerationTriangleBytes, INPUT_USAGE);
        u64 first = 0;
        for (size_t i = 0; i < inputs.size(); ++i) {
            geometries.push_back({
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                .pNext = nullptr,
                .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
                .geometry{.triangles{
                    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                    .pNext = nullptr,
                    .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
                    .vertexData{.deviceAddress =
                                    arena.inputs->address + first * VC::AccelerationTriangleBytes},
                    .vertexStride = VC::AccelerationTriangleBytes / 3,
                    .maxVertex = counts[i] != 0 ? counts[i] * 3 - 1 : 0,
                    .indexType = VK_INDEX_TYPE_NONE_KHR,
                    .indexData{.deviceAddress = 0},
                    .transformData{.deviceAddress = 0},
                }},
                .flags = (inputs[i].input.flags & INPUT_OPAQUE) != 0
                             ? VkGeometryFlagsKHR{VK_GEOMETRY_OPAQUE_BIT_KHR}
                             : VkGeometryFlagsKHR{0},
            });
            first += counts[i];
        }
    }
    for (const u32 count : counts) {
        ranges.push_back({
            .primitiveCount = count,
            .primitiveOffset = 0,
            .firstVertex = 0,
            .transformOffset = 0,
        });
    }

    VkAccelerationStructureBuildGeometryInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .pNext = nullptr,
        .type = top_level ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                          : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = (flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR) != 0
                     ? VkBuildAccelerationStructureFlagsKHR{
                           VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR}
                     : VkBuildAccelerationStructureFlagsKHR{
                           VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR},
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .srcAccelerationStructure = VK_NULL_HANDLE,
        .dstAccelerationStructure = VK_NULL_HANDLE,
        .geometryCount = static_cast<u32>(geometries.size()),
        .pGeometries = geometries.data(),
        .ppGeometries = nullptr,
        .scratchData{.deviceAddress = 0},
    };
    const auto sizes = device.GetLogical().GetAccelerationStructureBuildSizesKHR(info,
                                                                                 counts.data());
    Reserve(arena.scratch, sizes.buildScratchSize + SCRATCH_ALIGNMENT,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

    const VC::TriangleStructureLayout layout =
        VC::MakeTriangleStructureLayout(static_cast<u32>(inputs.size()), primitives);
    const u64 guest_size = top_level ? VC::InstanceStructureSize(primitives) : layout.size;
    const std::shared_ptr<const Host> host =
        Prepare(guest, guest_size, sizes, top_level, result.pool_serial);
    info.dstAccelerationStructure = *host->handle;
    info.scratchData.deviceAddress = Common::AlignUp(arena.scratch->address, SCRATCH_ALIGNMENT);

    BarrierBefore(cmd);
    const u64 header_size = top_level ? VC::AccelerationHeaderBytes : layout.primitive_map;
    const UploadSlice header = upload(header_size, 16);
    const std::span<u8> bytes{header.pointer, header_size};
    std::ranges::fill(bytes, u8{0});
    if (!top_level) {
        Put(bytes, VC::AccelerationBlocksOffset, layout.blocks);
        Put(bytes, VC::AccelerationGeometryTableOffset, layout.geometry_table);
        Put(bytes, VC::AccelerationPrimitiveMapOffset, layout.primitive_map);
        u32 first = 0;
        for (size_t i = 0; i < counts.size(); ++i) {
            Put(bytes, layout.geometry_table + i * VC::AccelerationGeometryBytes, first);
            first += counts[i];
        }
    }
    CopyUpload(cmd, header, result.buffer, result.offset, header_size);

    if (top_level && counts[0] == 0) {
        Entry& entry = entries.at(guest);
        if (entry.references) {
            retire(std::move(entry.references));
        }
    } else if (top_level) {
        const std::shared_ptr<const References> current = CurrentReferences();
        const u64 table_size = (std::max<u64>)(current->size(), 1) * sizeof(TableEntry);
        if (arena.table_references.lock() != current) {
            Reserve(arena.table, table_size, INPUT_USAGE);
            const UploadSlice table = upload(table_size, 16);
            std::memset(table.pointer, 0, table_size);
            for (size_t i = 0; i < current->size(); ++i) {
                const TableEntry entry{(*current)[i].guest, (*current)[i].host->address};
                std::memcpy(table.pointer + i * sizeof(entry), &entry, sizeof(entry));
            }
            CopyUpload(cmd, table, *arena.table->handle, 0, table_size);
            Barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            arena.table_references = current;
        }
        Entry& entry = entries.at(guest);
        if (entry.references && entry.references != current) {
            retire(std::move(entry.references));
        }
        entry.references = current;

        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *instances_pipeline);
        Dispatch(cmd, counts[0], [&](u32 first) {
            cmd.PushConstants(*pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                              InstanceConstants{
                                  .source = inputs[0].vertices,
                                  .host_instances = arena.inputs->address,
                                  .records = result.address + VC::AccelerationHeaderBytes,
                                  .table = arena.table->address,
                                  .count = counts[0],
                                  .table_count = static_cast<u32>(current->size()),
                                  .first = first,
                                  .pad = 0,
                              });
        });
    } else {
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *triangles_pipeline);
        u32 first_primitive = 0;
        for (size_t i = 0; i < inputs.size(); ++i) {
            const ResolvedAccelerationInput& input = inputs[i];
            Dispatch(cmd, counts[i], [&](u32 first) {
                cmd.PushConstants(
                    *pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                    TriangleConstants{
                        .vertices = input.vertices,
                        .indices = input.indices,
                        .transform = input.transform,
                        .host_vertices = arena.inputs->address,
                        .blocks = result.address + layout.blocks,
                        .primitive_map = result.address + layout.primitive_map,
                        .first_primitive = first_primitive,
                        .first_triangle = first,
                        .triangles = counts[i],
                        .vertex_count = input.input.count,
                        .stride = input.input.stride,
                        .format = input.input.format,
                        .index_type = input.indices != 0 ? input.input.index_type : INDEX_TYPE_NONE,
                        .pad = 0,
                    });
            });
            first_primitive += counts[i];
        }
    }
    Barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_SHADER_READ_BIT);
    cmd.BuildAccelerationStructureKHR(info, ranges.data());
}

void AccelerationStructures::Copy(vk::CommandBuffer cmd, u64 source,
                                  const GuestRange& source_range, u64 destination,
                                  const GuestRange& destination_range) {
    const auto it = entries.find(source);
    if (it == entries.end() || source == destination) {
        return;
    }
    Entry entry = it->second;
    entry.pool_serial = destination_range.pool_serial;
    Forget(destination, entry.size);
    entries.insert_or_assign(destination, entry);
    if (!entry.top_level) {
        references.reset();
    }
    ++generation;

    BarrierBefore(cmd);
    cmd.CopyBuffer(source_range.buffer, destination_range.buffer,
                   VkBufferCopy{.srcOffset = source_range.offset,
                                .dstOffset = destination_range.offset,
                                .size = entry.size});
}

}
