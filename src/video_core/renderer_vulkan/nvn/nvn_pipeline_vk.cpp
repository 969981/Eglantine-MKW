// SPDX-FileCopyrightText: Copyright (c) 2026 seedds (nxnative)
// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later AND MIT


#include <algorithm>
#include <array>
#include <span>
#include <utility>

#include <boost/container/small_vector.hpp>
#include <fmt/format.h>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "video_core/nvn/shader/nvn_driver_layout.h"
#include "video_core/renderer_vulkan/nvn/nvn_bindless.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_impl.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::Nvn {

using Shader::Backend::SPIRV::RenderAreaLayout;
using Shader::Backend::SPIRV::RescalingLayout;

std::span<const VkSubpassDependency> RenderPassDependencies(bool sync_diet) {
    constexpr VkAccessFlags ALL_ACCESS = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    static constexpr std::array<VkSubpassDependency, 3> DEPENDENCIES{{
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            .srcAccessMask = ALL_ACCESS,
            .dstAccessMask = ALL_ACCESS,
            .dependencyFlags = 0,
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            .srcAccessMask = ALL_ACCESS,
            .dstAccessMask = ALL_ACCESS,
            .dependencyFlags = 0,
        },
        {
            .srcSubpass = 0,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            .srcAccessMask =
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        },
    }};
    return sync_diet ? std::span<const VkSubpassDependency>{DEPENDENCIES}.subspan(2)
                     : std::span<const VkSubpassDependency>{DEPENDENCIES};
}


VkRenderPass PipelineCache::Impl::GetRenderPass(const RenderPassKey& key,
                                                bool read_only_depth, u16 clear_mask) {
    std::scoped_lock lock{render_pass_mutex};
    if (clear_mask == 0) {
        auto& passes = read_only_depth ? read_only_depth_passes : render_passes;
        if (const auto it = passes.find(key); it != passes.end()) {
            return *it->second;
        }
    } else {
        const ClearRenderPassKey clear_key{key, clear_mask, read_only_depth};
        if (const auto it = clear_render_passes.find(clear_key); it != clear_render_passes.end()) {
            return *it->second;
        }
    }
    const VkSampleCountFlagBits samples =
        static_cast<VkSampleCountFlagBits>(key.samples == 0 ? 1 : key.samples);
    boost::container::small_vector<VkAttachmentDescription, MAX_COLOR_TARGETS + 1> descriptions;
    std::array<VkAttachmentReference, MAX_COLOR_TARGETS> color_references{};
    u32 color_count = 0;
    for (u32 slot = 0; slot < MAX_COLOR_TARGETS; ++slot) {
        const auto format = static_cast<VkFormat>(key.color[slot]);
        if (format == VK_FORMAT_UNDEFINED) {
            color_references[slot] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
            continue;
        }
        color_references[slot] = {static_cast<u32>(descriptions.size()),
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        const bool clear_color = (clear_mask & (1u << slot)) != 0;
        descriptions.push_back({
            .flags = 0,
            .format = format,
            .samples = samples,
            .loadOp = clear_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        });
        color_count = slot + 1;
    }
    const auto depth_format = static_cast<VkFormat>(key.depth);
    VkAttachmentReference depth_reference{};
    const bool has_depth_attachment = depth_format != VK_FORMAT_UNDEFINED;
    if (has_depth_attachment) {
        const VkImageLayout depth_layout = read_only_depth
            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_reference = {static_cast<u32>(descriptions.size()), depth_layout};
        const bool depth = FormatHasDepth(depth_format);
        const bool stencil = FormatHasStencil(depth_format);
        const bool clear_depth = (clear_mask & RENDER_PASS_CLEAR_DEPTH) != 0;
        const bool clear_stencil = (clear_mask & RENDER_PASS_CLEAR_STENCIL) != 0;
        descriptions.push_back({
            .flags = 0,
            .format = depth_format,
            .samples = samples,
            .loadOp = !depth      ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                      : clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                    : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = read_only_depth ? VK_ATTACHMENT_STORE_OP_NONE
                       : depth ? VK_ATTACHMENT_STORE_OP_STORE
                               : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .stencilLoadOp = !stencil      ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                             : clear_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = read_only_depth ? VK_ATTACHMENT_STORE_OP_NONE
                              : stencil ? VK_ATTACHMENT_STORE_OP_STORE
                                        : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = depth_layout,
            .finalLayout = depth_layout,
        });
    }
    const VkSubpassDescription subpass{
        .flags = 0,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = 0,
        .pInputAttachments = nullptr,
        .colorAttachmentCount = color_count,
        .pColorAttachments = color_count != 0 ? color_references.data() : nullptr,
        .pResolveAttachments = nullptr,
        .pDepthStencilAttachment = has_depth_attachment ? &depth_reference : nullptr,
        .preserveAttachmentCount = 0,
        .pPreserveAttachments = nullptr,
    };
    const std::span<const VkSubpassDependency> dependencies =
        RenderPassDependencies(options.sync_diet);
    vk::RenderPass pass = device.GetLogical().CreateRenderPass({
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .attachmentCount = static_cast<u32>(descriptions.size()),
        .pAttachments = descriptions.empty() ? nullptr : descriptions.data(),
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = static_cast<u32>(dependencies.size()),
        .pDependencies = dependencies.data(),
    });
    const VkRenderPass handle = *pass;
    if (clear_mask == 0) {
        auto& passes = read_only_depth ? read_only_depth_passes : render_passes;
        passes.emplace(key, std::move(pass));
    } else {
        clear_render_passes.emplace(ClearRenderPassKey{key, clear_mask, read_only_depth},
                                    std::move(pass));
    }
    return handle;
}

bool PipelineCache::Impl::CanUsePush(u32 descriptor_count) const {
    if (!device.IsKhrPushDescriptorSupported() || descriptor_count > device.MaxPushDescriptors()) {
        return false;
    }
    return !device.IsExtDescriptorBufferSupported() ||
           device.DescriptorBufferProperties().bufferlessPushDescriptors;
}

std::shared_ptr<const SharedPipelineLayout> PipelineCache::Impl::CreateLayoutObjects(
    const VC::DescriptorLayout& descriptors, bool is_compute, VkShaderStageFlags push_stages,
    const EmulatedMeshArtifact* emulated_mesh) {
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 32> bindings;
    u32 total = 0;
    bool can_template = !descriptors.bindings.empty();
    DescriptorTemplateLayout descriptor_scratch;
    for (const VC::DescriptorBinding& binding : descriptors.bindings) {
        const VkDescriptorType type = static_cast<VkDescriptorType>(binding.kind);
        VkShaderStageFlags stage_flags = StageFlagsOf(binding);
        constexpr VkShaderStageFlags mesh_stages =
            VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
        if (emulated_mesh && (stage_flags & mesh_stages) != 0) {
            stage_flags = (stage_flags & ~mesh_stages) | VK_SHADER_STAGE_COMPUTE_BIT;
        }
        bindings.push_back({
            .binding = binding.binding,
            .descriptorType = type,
            .descriptorCount = std::max<u32>(binding.count, 1),
            .stageFlags = stage_flags,
            .pImmutableSamplers = nullptr,
        });
        total += std::max<u32>(binding.count, 1);
        const auto section = DescriptorTemplateLayout::SectionOf(type);
        can_template &= binding.count != 0 && section != DescriptorTemplateLayout::Count;
        if (section != DescriptorTemplateLayout::Count) {
            descriptor_scratch.counts[section] += binding.count;
        }
    }
    if (emulated_mesh) {
        const u32 count = emulated_mesh->has_task ? 4 : 1;
        for (u32 i = 0; i < count; ++i) {
            bindings.push_back({
                .binding = emulated_mesh->output_binding + i,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT |
                              (i == 0 || i == 3 ? VK_SHADER_STAGE_VERTEX_BIT : 0u),
            });
        }
        can_template = false;
    }
    const bool push_descriptors = !emulated_mesh && !bindings.empty() && CanUsePush(total);
    const bool partially_bound =
        !bindings.empty() && !push_descriptors && device.IsDescriptorBindingPartiallyBoundSupported();
    u32 push_constant_size = 0;
    if (descriptors.UsesPushConstants()) {
        const u32 skip = is_compute ? static_cast<u32>(sizeof(RescalingLayout::down_factor)) : 0u;
        push_constant_size = static_cast<u32>(sizeof(RescalingLayout)) - skip +
                             static_cast<u32>(sizeof(RenderAreaLayout));
    }

    std::vector<u32> key;
    key.reserve(8 + bindings.size() * 4);
    key.insert(key.end(), {is_compute ? 1u : 0u, push_descriptors ? 1u : 0u,
                           partially_bound ? 1u : 0u,
                           descriptors.uses_bindless_table ? 1u : 0u,
                           can_template ? 1u : 0u,
                           static_cast<u32>(push_stages), push_constant_size,
                           static_cast<u32>(bindings.size())});
    for (size_t i = 0; i < bindings.size(); ++i) {
        const auto& entry = bindings[i];
        key.insert(key.end(), {entry.binding, static_cast<u32>(entry.descriptorType),
                               descriptors.bindings[i].count, static_cast<u32>(entry.stageFlags)});
    }
    {
        std::scoped_lock lock{layout_cache_mutex};
        if (const auto it = layout_cache.find(key); it != layout_cache.end()) {
            return it->second;
        }
    }

    auto out = std::make_shared<SharedPipelineLayout>();
    out->descriptor_scratch = descriptor_scratch;
    out->push_descriptors = push_descriptors;
    out->push_constant_size = push_constant_size;
    if (!bindings.empty()) {
        boost::container::small_vector<VkDescriptorBindingFlags, 32> binding_flags;
        VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags_ci{};
        const void* next = nullptr;
        if (partially_bound) {
            binding_flags.assign(bindings.size(), VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
            binding_flags_ci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                .pNext = nullptr,
                .bindingCount = static_cast<u32>(binding_flags.size()),
                .pBindingFlags = binding_flags.data(),
            };
            next = &binding_flags_ci;
        }
        out->set_layout = device.GetLogical().CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = next,
            .flags = out->push_descriptors
                         ? static_cast<VkDescriptorSetLayoutCreateFlags>(
                               VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR)
                         : VkDescriptorSetLayoutCreateFlags{0},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
    }
    if (descriptors.uses_bindless_table) {
        if (bindings.empty()) {
            out->set_layout = device.GetLogical().CreateDescriptorSetLayout({
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .bindingCount = 0,
                .pBindings = nullptr,
            });
        }
        out->bindless_layout = MakeBindlessSetLayout(device);
    }
    VkPushConstantRange range{
        .stageFlags = push_stages,
        .offset = 0,
        .size = push_constant_size,
    };
    const std::array<VkDescriptorSetLayout, 2> set_handles{
        *out->set_layout, out->bindless_layout ? *out->bindless_layout : VK_NULL_HANDLE};
    const u32 set_count = out->bindless_layout ? 2u : (set_handles[0] != VK_NULL_HANDLE ? 1u : 0u);
    out->layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = set_count,
        .pSetLayouts = set_count != 0 ? set_handles.data() : nullptr,
        .pushConstantRangeCount = range.size != 0 ? 1u : 0u,
        .pPushConstantRanges = range.size != 0 ? &range : nullptr,
    });
    if (can_template) {
        boost::container::small_vector<VkDescriptorUpdateTemplateEntry, 32> template_entries;
        auto offsets = descriptor_scratch.Offsets();
        for (const auto& binding : bindings) {
            template_entries.push_back(DescriptorTemplateLayout::Entry(binding, offsets));
        }
        out->update_template = device.GetLogical().CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<u32>(template_entries.size()),
            .pDescriptorUpdateEntries = template_entries.data(),
            .templateType = out->push_descriptors
                                ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR
                                : VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
            .descriptorSetLayout = *out->set_layout,
            .pipelineBindPoint =
                is_compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
            .pipelineLayout = *out->layout,
            .set = 0,
        });
    }
    std::scoped_lock lock{layout_cache_mutex};
    const auto [it, inserted] = layout_cache.try_emplace(std::move(key), std::move(out));
    return it->second;
}

void PipelineBase::SetDescriptors(VC::DescriptorLayout merged) {
    descriptors_read_only = !merged.stores_raw_global_memory &&
                            std::ranges::none_of(merged.bindings, &VC::DescriptorBinding::is_written);
    has_combined_images = std::ranges::any_of(merged.bindings, [](const auto& binding) {
        return binding.kind == VC::DescriptorKind::CombinedImageSampler;
    });
    has_storage_images = std::ranges::any_of(merged.bindings, [](const auto& binding) {
        return binding.kind == VC::DescriptorKind::StorageImage;
    });
    descriptors = std::move(merged);
}

VC::DescriptorLayout PipelineCache::Impl::MergeLayouts(
    std::span<const StageArtifact* const> stages) {
    VC::DescriptorLayout merged;
    bool raw_stores_not_through = false;
    for (const StageArtifact* stage : stages) {
        if (stage == nullptr) {
            continue;
        }
        const VC::DescriptorLayout& slice = stage->record->layout;
        merged.bindings.insert(merged.bindings.end(), slice.bindings.begin(), slice.bindings.end());
        merged.raw_pointers.insert(merged.raw_pointers.end(), slice.raw_pointers.begin(),
                                   slice.raw_pointers.end());
        merged.uses_rescaling_uniform |= slice.uses_rescaling_uniform;
        merged.uses_render_area |= slice.uses_render_area;
        merged.uses_raw_global_memory |= slice.uses_raw_global_memory;
        merged.stores_raw_global_memory |= slice.stores_raw_global_memory;
        merged.requires_guest_warp |= slice.requires_guest_warp;
        merged.uses_cooperative_matrix |= slice.uses_cooperative_matrix;
        merged.uses_bindless_table |= slice.uses_bindless_table;
        merged.bindless_types_mask |= slice.bindless_types_mask;
        raw_stores_not_through |=
            slice.stores_raw_global_memory && !slice.raw_stores_written_through;
        merged.unsupported_count += slice.unsupported_count;
        merged.binding_count = std::max(merged.binding_count, slice.binding_count);
    }
    merged.raw_stores_written_through = merged.stores_raw_global_memory && !raw_stores_not_through;
    if (!merged.AllSupported()) {
        std::set<std::string> issues;
        for (const StageArtifact* stage : stages) {
            if (stage == nullptr) {
                continue;
            }
            for (const VC::DescriptorBinding& binding : stage->record->layout.bindings) {
                if (!binding.supported) {
                    issues.insert(fmt::format("{} {:016x}: {}", StageNameOf(stage->record->stage),
                                              stage->record->program_hash, binding.issue));
                }
            }
        }
        for (const std::string& issue : issues) {
            NoteIssue("layout: " + FirstLine(issue));
        }
    }
    return merged;
}

void PipelineCache::Impl::FillStages(PipelineBase& pipeline,
                                     std::span<const StageArtifact* const> stages) {
    if (ShaderLog::Enabled()) {
        pipeline.log = std::make_shared<PipelineLogInfo>();
    }
    pipeline.queries_combined_only = true;
    for (const StageArtifact* stage : stages) {
        if (stage == nullptr) {
            continue;
        }
        const Disk::ShaderRecord& record = *stage->record;
        if (pipeline.log) {
            pipeline.log->records[record.stage] = stage->record;
        }
        PipelineStage& out = pipeline.stages[record.stage];
        out.present = true;
        out.stage = record.stage;
        out.program_constants = stage->constants;
        out.workgroup_size = record.workgroup_size;
        out.shared_memory_size = record.shared_memory_size;
        for (const TextureQuery& q : record.queries) {
            pipeline.queries_combined_only &= q.IsCombined();
            if (q.record.bank != VC::HandleBank || q.stage >= 8) {
                pipeline.queries_handle_bank_only = false;
            }
            if (q.stage < 32) {
                pipeline.query_stage_mask |= 1u << q.stage;
            }
        }
        pipeline.queries.insert(pipeline.queries.end(), record.queries.begin(),
                                record.queries.end());
    }
}

namespace {

vk::ShaderModule CreateModule(const Device& device, std::span<const u32> spirv) {
    return device.GetLogical().CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spirv.size_bytes(),
        .pCode = spirv.data(),
    });
}

vk::Pipeline CreateCompute(const Device& device, VkPipelineLayout layout, VkShaderModule module,
                           VkPipelineCache cache, const Disk::ShaderRecord* record = nullptr) {
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
        .requiredSubgroupSize = GuestWarpSize,
    };
    const bool force_guest_warp = record && record->layout.requires_guest_warp &&
                                  device.CanRequireGuestWarpForCompute(record->workgroup_size);
    const bool require_full_subgroups = force_guest_warp &&
                                        device.SupportsFullComputeSubgroups() &&
                                        record->workgroup_size[0] % GuestWarpSize == 0;
    return device.GetLogical().CreateComputePipeline(
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage =
                {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = force_guest_warp ? &subgroup : nullptr,
                    .flags =
                        require_full_subgroups
                            ? VkPipelineShaderStageCreateFlags{VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT}
                            : 0U,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = module,
                    .pName = "main",
                },
            .layout = layout,
            .basePipelineIndex = -1,
        },
        cache);
}

}

const MeshEmulationHelpers* PipelineCache::Impl::GetMeshEmulationHelpers() {
    std::scoped_lock lock{mesh_helpers_mutex};
    if (mesh_helpers || mesh_helpers_failed) {
        return mesh_helpers.get();
    }
    using namespace Shader::Backend::SPIRV;
    try {
        auto helpers = std::make_unique<MeshEmulationHelpers>();
        const auto create = [&](std::span<const u32> spirv, u32 binding_count, u32 push_size,
                                vk::DescriptorSetLayout& set, vk::PipelineLayout& layout,
                                vk::Pipeline& pipeline) {
            std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
            for (u32 i = 0; i < binding_count; ++i) {
                bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                               VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
            }
            set = device.GetLogical().CreateDescriptorSetLayout({
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .bindingCount = binding_count,
                .pBindings = bindings.data(),
            });
            const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
            layout = device.GetLogical().CreatePipelineLayout({
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1,
                .pSetLayouts = set.address(),
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &range,
            });
            const auto module = CreateModule(device, spirv);
            pipeline = CreateCompute(device, *layout, *module, VK_NULL_HANDLE);
        };
        create(EmitMeshEmulationDistribution(profile, MeshDistribution::DedicatedOutput), 3,
               sizeof(MeshEmulationDistributionConstants), helpers->distribution_set_layout,
               helpers->distribution_layout, helpers->distribution_pipeline);
        create(EmitMeshEmulationDistribution(profile, MeshDistribution::DedicatedOutputIndirect), 4,
               sizeof(MeshEmulationDistributionConstants), helpers->indirect_dist_set_layout,
               helpers->indirect_dist_layout, helpers->indirect_dist_pipeline);
        create(EmitMeshEmulationIndirectClamp(profile), 4,
               sizeof(MeshEmulationIndirectConstants), helpers->indirect_clamp_set_layout,
               helpers->indirect_clamp_layout, helpers->indirect_clamp_pipeline);
        mesh_helpers = std::move(helpers);
    } catch (const vk::Exception& e) {
        mesh_helpers_failed = true;
        NoteIssue(fmt::format("pipeline: mesh emulation helper creation failed: {}",
                              FirstLine(e.what())));
    }
    return mesh_helpers.get();
}

std::shared_ptr<GraphicsPipeline> PipelineCache::Impl::AssembleGraphics(
    const GraphicsFixedState& state, const RenderPassKey& targets,
    const std::array<const StageArtifact*, GRAPHICS_STAGE_COUNT>& stages,
    const std::shared_ptr<ShaderSet>& gpl_set, Assembly mode, u32* missing_parts,
    const EmulatedMeshArtifact* emulated_mesh) {
    try {
        auto pipeline = std::make_shared<GraphicsPipeline>();
        pipeline->render_pass = GetRenderPass(targets);

        std::array<const StageArtifact*, PIPELINE_ORDER.size()> ordered{};
        for (size_t i = 0; i < PIPELINE_ORDER.size(); ++i) {
            ordered[i] = stages[PIPELINE_ORDER[i]];
        }
        const bool mesh = stages[STAGE_MESH] != nullptr;
        if (mesh && !emulated_mesh && !device.IsExtMeshShaderSupported()) {
            NoteIssue("pipeline: task/mesh programs need VK_EXT_mesh_shader with task and mesh "
                      "shaders; their draws are skipped");
            return nullptr;
        }
        VkShaderStageFlags push_stages = VK_SHADER_STAGE_ALL_GRAPHICS;
        if (emulated_mesh) {
            push_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                          VK_SHADER_STAGE_COMPUTE_BIT;
        } else if (mesh) {
            push_stages = VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT |
                          VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        pipeline->SetDescriptors(MergeLayouts(ordered));
        const std::shared_ptr<const SharedPipelineLayout> layout =
            CreateLayoutObjects(pipeline->descriptors, false, push_stages, emulated_mesh);
        std::optional<VkPrimitiveTopology> emulated_topology;
        if (emulated_mesh) {
            auto& emulation = pipeline->mesh_emulation.emplace(GraphicsPipeline::MeshEmulation{});
            emulation.has_task = emulated_mesh->has_task;
            emulation.output_binding = emulated_mesh->output_binding;
            emulation.payload_stride = emulated_mesh->payload_stride;
            emulation.block_words = emulated_mesh->block_words;
            emulation.vertices_per_group =
                emulated_mesh->max_primitives * emulated_mesh->primitive_vertices;
            switch (emulated_mesh->topology) {
            case 0:
                emulated_topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
                break;
            case 1:
                emulated_topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
                break;
            default:
                emulated_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                break;
            }
        }
        if (gpl_set) {
            CreateShaderSetObjects(*gpl_set, layout);
        }

        u32 flags = 0;
        boost::container::small_vector<vk::ShaderModule, GRAPHICS_STAGE_COUNT> modules;
        boost::container::small_vector<VkPipelineShaderStageCreateInfo, GRAPHICS_STAGE_COUNT>
            stage_infos;
        const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
            .pNext = nullptr,
            .requiredSubgroupSize = GuestWarpSize,
        };
        bool has_tessellation = false;
        for (const StageArtifact* stage : ordered) {
            if (stage == nullptr) {
                continue;
            }
            const Disk::ShaderRecord& record = *stage->record;
            flags |= record.flags;
            if (emulated_mesh && record.stage != STAGE_FRAGMENT) {
                if (record.stage == STAGE_TASK || record.stage == STAGE_MESH) {
                    auto& emulation = *pipeline->mesh_emulation;
                    const auto module = CreateModule(device, record.spirv);
                    auto& mesh_stage = record.stage == STAGE_TASK ? emulation.task_pipeline
                                                                  : emulation.mesh_pipeline;
                    mesh_stage =
                        CreateCompute(device, *layout->layout, *module, *vk_cache, &record);
                }
                continue;
            }
            has_tessellation |=
                record.stage == STAGE_TESS_CONTROL || record.stage == STAGE_TESS_EVAL;
            VkShaderModule module = VK_NULL_HANDLE;
            if (gpl_set) {
                module = *gpl_set->modules[record.stage]->module;
            } else {
                const VkResult status = BuildShader(device, record.spirv, modules.emplace_back());
                if (status != VK_SUCCESS) {
                    ++stat_failures;
                    NoteIssue(fmt::format("pipeline: Vulkan rejected graphics shader {:016x}: {}",
                                          record.program_hash, vk::Exception(status).what()));
                    return nullptr;
                }
                module = *modules.back();
            }
            const VkShaderStageFlagBits vk_stage = VkStageOf(record.stage);
            const bool guest_warp = record.layout.requires_guest_warp &&
                                    device.IsExtSubgroupSizeControlSupported() &&
                                    device.IsGuestWarpSizeSupported(vk_stage);
            stage_infos.push_back({
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = guest_warp ? &subgroup_size_ci : nullptr,
                .flags = 0,
                .stage = vk_stage,
                .module = module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            });
        }
        if (emulated_mesh) {
            modules.push_back(CreateModule(device, emulated_mesh->vertex_spirv));
            stage_infos.push_back({
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = *modules.back(),
                .pName = "main",
            });
        }
        u32 viewport_count = 1;
        if (!emulated_mesh && (flags & Disk::SHADER_STORES_VIEWPORT_INDEX) != 0 &&
            device.SupportsMultiViewport()) {
            viewport_count = std::min<u32>(MAX_VIEWPORTS, device.GetMaxViewports());
        }
        const StageArtifact* const vertex = stages[STAGE_VERTEX];
        const StageArtifact* const fragment = stages[STAGE_FRAGMENT];
        pipeline->viewport_count = viewport_count;
        pipeline->attributes_read = vertex != nullptr ? vertex->record->attributes_read : 0;
        pipeline->input_types = vertex != nullptr ? vertex->record->input_types : 0;
        pipeline->color_outputs_written =
            fragment != nullptr ? fragment->record->outputs_written : 0;
        pipeline->dynamic_vertex_input = !mesh && vertex_input_mode == VertexInputMode::Dynamic;
        pipeline->mesh = mesh;
        u32 color_attachment_count = 0;
        for (u32 slot = 0; slot < MAX_COLOR_TARGETS; ++slot) {
            if (targets.color[slot] != VK_FORMAT_UNDEFINED) {
                color_attachment_count = slot + 1;
            }
        }
        pipeline->color_attachment_count = color_attachment_count;
        if (options.dedup_dynamic_state) {
            pipeline->dynamic_fixed = dynamic_caps.fixed;
            pipeline->dynamic_polygon_mode = dynamic_caps.fixed && dynamic_caps.polygon_mode;
            pipeline->dynamic_depth_clamp = dynamic_caps.fixed && dynamic_caps.depth_clamp;
            pipeline->dynamic_provoking_vertex =
                dynamic_caps.fixed && dynamic_caps.provoking_vertex;
            pipeline->dynamic_patch_control_points =
                dynamic_caps.fixed && has_tessellation && dynamic_caps.patch_control_points;
            pipeline->dynamic_blend = dynamic_caps.blend && color_attachment_count > 0;
            pipeline->dynamic_alpha_to_coverage = dynamic_caps.alpha_to_coverage;
            pipeline->fixed_values = MakeDynamicFixedState(state);
        } else {
            pipeline->dynamic_fixed = gpl_set && gpl_dynamic_fixed;
            if (pipeline->dynamic_fixed) {
                pipeline->dynamic_polygon_mode = device.SupportsDynamicState3PolygonMode();
                pipeline->dynamic_depth_clamp = device.SupportsDynamicState3DepthClampEnable();
                pipeline->dynamic_provoking_vertex =
                    device.SupportsDynamicState3ProvokingVertexMode() &&
                    device.SupportsProvokingVertexLastMode();
                pipeline->dynamic_patch_control_points =
                    has_tessellation && device.SupportsDynamicState2PatchControlPoints();
                pipeline->fixed_values = MakeDynamicFixedState(state);
            }
        }

        std::vector<std::string> issues;
        GraphicsPipelineDescription description;
        DescribeGraphicsPipeline(
            device,
            GraphicsPipelineParams{
                .state = &state,
                .targets = &targets,
                .render_pass = pipeline->render_pass,
                .layout = gpl_set ? *gpl_set->layout->layout : *layout->layout,
                .stages = stage_infos,
                .viewport_count = viewport_count,
                .attributes_read = pipeline->attributes_read,
                .color_outputs_written = pipeline->color_outputs_written,
                .has_tessellation = has_tessellation,
                .mesh = mesh,
                .emulated_mesh_topology = emulated_topology,
                .vertex_input = vertex_input_mode,
                .dynamic_fixed = pipeline->dynamic_fixed,
                .dynamic_blend = pipeline->dynamic_blend,
                .dynamic_alpha_to_coverage = pipeline->dynamic_alpha_to_coverage,
            },
            description, issues);
        for (const std::string& issue : issues) {
            NoteIssue(issue);
        }
        const std::shared_ptr<const void> library_owner{gpl_set,
                                                        gpl_set ? gpl_set->layout.get() : nullptr};
        if (gpl_set && mode == Assembly::WarmParts) {
            if (library_cache->WarmParts(description.ci, *vk_cache, library_owner)) {
                ++stat_gpl_warmed;
            }
            return nullptr;
        }
        const bool ready_only = mode == Assembly::LinkReady || mode == Assembly::ProbeReady;
        if (ready_only) {
            const u32 missing = library_cache->MissingParts(description.ci, library_owner);
            if (missing_parts != nullptr) {
                *missing_parts = missing;
            }
            if (missing != 0) {
                return nullptr;
            }
            if (mode == Assembly::ProbeReady) {
                return pipeline;
            }
        }
        if (gpl_set) {
            try {
                bool cached = false;
                auto* workers_for_parts = mode == Assembly::Live ? part_workers.get() : nullptr;
                pipeline->pipeline = library_cache->Link(description.ci, *vk_cache, library_owner,
                                                         ready_only, workers_for_parts, &cached);
                if (pipeline->pipeline && cached) {
                    ++stat_gpl_cached_links;
                }
            } catch (const vk::Exception& e) {
                NoteIssue(fmt::format("pipeline: library link failed, compiling whole: {}",
                                      FirstLine(e.what())));
                pipeline->pipeline = vk::Pipeline{};
            }
            if (ready_only && !pipeline->pipeline) {
                return nullptr;
            }
            pipeline->fast_linked = static_cast<bool>(pipeline->pipeline);
            if (pipeline->fast_linked) {
                pipeline->linked_library_cache = library_cache;
                ++stat_gpl_fast_links;
            } else {
                ++stat_gpl_whole;
                description.ci.layout = *layout->layout;
            }
        }
        if (!pipeline->pipeline) {
            pipeline->pipeline =
                device.GetLogical().CreateGraphicsPipeline(description.ci, *vk_cache);
        }
        pipeline->shared_layout = layout;
        pipeline->layout = *layout->layout;
        pipeline->set_layout = layout->set_layout ? *layout->set_layout : VK_NULL_HANDLE;
        pipeline->bindless_layout =
            layout->bindless_layout ? *layout->bindless_layout : VK_NULL_HANDLE;
        pipeline->update_template =
            layout->update_template ? *layout->update_template : VK_NULL_HANDLE;
        pipeline->push_descriptors = layout->push_descriptors;
        pipeline->push_constant_size = layout->push_constant_size;
        pipeline->push_constant_stages = push_stages;
        pipeline->combined_images = CombinedImageReads::From(pipeline->descriptors);
        FillStages(*pipeline, ordered);
        return pipeline;
    } catch (const vk::Exception& e) {
        ++stat_failures;
        NoteIssue(fmt::format("pipeline: Vulkan error creating a graphics pipeline: {}",
                              FirstLine(e.what())));
    } catch (const std::exception& e) {
        ++stat_failures;
        NoteIssue(fmt::format("pipeline: exception creating a graphics pipeline: {}",
                              FirstLine(e.what())));
    }
    return nullptr;
}

std::shared_ptr<ComputePipeline> PipelineCache::Impl::AssembleCompute(
    const StageArtifact& stage, const VC::ComputeDriverLayout& compute_layout,
    bool wait_for_other) {
    try {
        auto pipeline = std::make_shared<ComputePipeline>();
        const std::array<const StageArtifact*, 1> single{&stage};
        pipeline->SetDescriptors(MergeLayouts(single));
        const std::shared_ptr<const SharedPipelineLayout> layout =
            CreateLayoutObjects(pipeline->descriptors, true, VK_SHADER_STAGE_COMPUTE_BIT);
        const Disk::ShaderRecord& record = *stage.record;
        const auto claim_start = std::chrono::steady_clock::now();
        const auto claim = compute_claims.Take(record.id, wait_for_other);
        if (claim.Outcome() == ComputeClaims::Result::Busy) {
            return nullptr;
        }
        if (claim.Outcome() == ComputeClaims::Result::Joined) {
            ++stat_compute_joined;
            stat_compute_joined_ns += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - claim_start)
                    .count());
        }
        vk::ShaderModule shader_module;
        const VkResult status = BuildShader(device, record.spirv, shader_module);
        if (status != VK_SUCCESS) {
            ++stat_failures;
            NoteIssue(fmt::format("pipeline: Vulkan rejected compute shader {:016x}: {}",
                                  record.program_hash, vk::Exception(status).what()));
            return nullptr;
        }
        const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
            .pNext = nullptr,
            .requiredSubgroupSize = GuestWarpSize,
        };
        const bool guest_warp = record.layout.requires_guest_warp &&
                                device.IsExtSubgroupSizeControlSupported() &&
                                device.IsGuestWarpSizeSupported(VK_SHADER_STAGE_COMPUTE_BIT);
        pipeline->pipeline = device.GetLogical().CreateComputePipeline(
            {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage =
                    {
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext = guest_warp ? &subgroup_size_ci : nullptr,
                        .flags = record.layout.uses_cooperative_matrix
                                     ? VkPipelineShaderStageCreateFlags{
                                           VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT}
                                     : VkPipelineShaderStageCreateFlags{},
                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                        .module = *shader_module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    },
                .layout = *layout->layout,
                .basePipelineHandle = VK_NULL_HANDLE,
                .basePipelineIndex = 0,
            },
            *vk_cache);
        pipeline->shared_layout = layout;
        pipeline->layout = *layout->layout;
        pipeline->set_layout = layout->set_layout ? *layout->set_layout : VK_NULL_HANDLE;
        pipeline->bindless_layout =
            layout->bindless_layout ? *layout->bindless_layout : VK_NULL_HANDLE;
        pipeline->update_template =
            layout->update_template ? *layout->update_template : VK_NULL_HANDLE;
        pipeline->push_descriptors = layout->push_descriptors;
        pipeline->push_constant_size = layout->push_constant_size;
        pipeline->push_constant_stages = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline->compute_layout = compute_layout;
        FillStages(*pipeline, single);
        return pipeline;
    } catch (const vk::Exception& e) {
        ++stat_failures;
        NoteIssue(fmt::format("pipeline: Vulkan error creating a compute pipeline: {}",
                              FirstLine(e.what())));
    } catch (const std::exception& e) {
        ++stat_failures;
        NoteIssue(fmt::format("pipeline: exception creating a compute pipeline: {}",
                              FirstLine(e.what())));
    }
    return nullptr;
}

}
