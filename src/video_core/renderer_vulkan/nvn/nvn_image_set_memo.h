// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/nvn/shader/nvn_driver_layout.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw_plan.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_cache.h"

namespace Vulkan::Nvn {

struct ImageSetWord {
    u32 texture{};
    u32 sampler{};
    u32 shape{};

    [[nodiscard]] static constexpr u32 ShapeOf(u32 type, u32 count, bool is_integer,
                                               bool word_pair) {
        return type | u32{is_integer} << 8 | u32{word_pair} << 9 | (count > 1 ? 1u << 10 : 0u);
    }
    [[nodiscard]] constexpr u32 TextureId() const {
        return VideoCommon::Nvn::TextureIdOf(texture);
    }
    [[nodiscard]] constexpr u32 SamplerId() const {
        return (texture | sampler) >> 20;
    }

    bool operator==(const ImageSetWord&) const = default;
};

struct ImageSetStamp {
    u64 submission{};
    u64 textures{};
    u64 samplers{};
    u64 sampler_snapshot{};

    bool operator==(const ImageSetStamp&) const = default;
};

class HandleTableMemo {
public:
    static constexpr size_t TABLES = 16;

    struct Key {
        u64 address{};
        u32 count{};
        u32 stride{};
        u32 texture_base{};

        bool operator==(const Key&) const = default;
    };

    struct Entry {
        u32 index{};
        u32 word{};
    };

    template <typename IsEmpty>
    [[nodiscard]] std::span<const Entry> Filled(const Key& key, const ImageSetStamp& stamp,
                                              std::span<const u8> bytes, IsEmpty&& is_empty) {
        Table* table = &tables.front();
        for (Table& candidate : tables) {
            if (candidate.key == key) {
                table = &candidate;
                break;
            }
            if (candidate.used < table->used) {
                table = &candidate;
            }
        }
        table->used = ++clock;
        if (table->key == key && table->stamp == stamp && std::ranges::equal(table->bytes, bytes)) {
            return table->filled;
        }
        table->key = key;
        table->stamp = stamp;
        table->bytes.assign(bytes.begin(), bytes.end());
        table->filled.clear();
        for (u32 i = 0; i < key.count; ++i) {
            u32 word;
            std::memcpy(&word, table->bytes.data() + size_t{i} * key.stride, sizeof(word));
            if (!is_empty(word)) {
                table->filled.push_back({i, word});
            }
        }
        return table->filled;
    }

private:
    struct Table {
        Key key;
        ImageSetStamp stamp;
        std::vector<u8> bytes;
        std::vector<Entry> filled;
        u64 used{};
    };
    std::array<Table, TABLES> tables;
    u64 clock{};
};

class ImageSetMemo {
public:
    static constexpr size_t MAX_IMAGES = CombinedImageReads::MAX_IMAGES;
    static constexpr size_t SETS = 4096;

    struct Item {
        Texture* texture{};
        const Storage* storage{};
        u64 texture_serial{};
        u64 sampler_serial{};
        u64 view_epoch{};
        VkFormat storage_format{};
        VkImageLayout storage_layout{};
    };

    struct Placeholder {
        std::weak_ptr<Texture> texture;
        u32 index{MAX_IMAGES};
        u32 binding{MAX_IMAGES};
        u32 layers{};
        bool row{};
    };

    [[nodiscard]] static VkImageView PlaceholderView(Texture& texture, const ViewKey& key) {
        const Storage& storage = *texture.storage;
        DescriptorView& view = texture.descriptor;
        if (view.storage != &storage || view.storage_format != storage.host.format ||
            view.key != key) {
            view = {.storage = &storage, .storage_format = storage.host.format, .key = key};
        }
        if (view.epoch != storage.view_epoch || storage.image_failed) {
            return VK_NULL_HANDLE;
        }
        return view.view;
    }

    struct Set {
        u64 hash{};
        u32 count{};
        u32 uses{};
        u32 binding_count{};
        ImageSetStamp stamp;
        std::array<ImageSetWord, MAX_IMAGES> words;
        std::array<Item, MAX_IMAGES> items;
        std::array<VkDescriptorImageInfo, MAX_IMAGES> infos;
        std::array<DrawPlan::ImageUse, MAX_IMAGES> images;
        std::array<DrawPlan::ImageBinding, MAX_IMAGES> bindings;
        bool tracked_images{};
        u32 sampled_in_general{};
        Placeholder placeholder;
    };

    [[nodiscard]] static u64 HashOf(std::span<const ImageSetWord> words) {
        return Hash(words.size(), [&](size_t i) { return words[i]; });
    }

    template <typename Stage, size_t N>
    [[nodiscard]] static u64 ReadCombined(const CombinedImageReads& reads,
                                          const std::array<Stage, N>& stages,
                                          std::vector<ImageSetWord>& words) {
        static_assert(N >= VC::ShaderStageCount);
        static_assert(std::tuple_size_v<decltype(Stage::combined)> >= VC::CombinedHandleSlots);
        words.resize(reads.count);
        return Hash(reads.count, [&](size_t i) {
            const auto& slot = reads.slots[i];
            const u32 handle = static_cast<u32>(stages[slot.stage].combined[slot.index]);
            const u32 shape = ImageSetWord::ShapeOf(slot.type, 1, slot.is_integer, false);
            words[i] = {handle, 0, shape};
            return words[i];
        });
    }

    template <typename TextureAt, typename SamplerAt, typename IsTarget>
    [[nodiscard]] const Set* Find(std::span<const ImageSetWord> words, u64 hash,
                                  const ImageSetStamp& stamp, TextureAt&& texture_at,
                                  SamplerAt&& sampler_at, IsTarget&& is_target) {
        if (sets.empty()) {
            return nullptr;
        }
        Set& set = sets[hash % SETS];
        if (set.hash != hash || set.count != words.size() ||
            !std::ranges::equal(words, std::span{set.words}.first(set.count))) {
            return nullptr;
        }
        if (set.stamp != stamp) {
            if (set.stamp.samplers != stamp.samplers ||
                set.stamp.sampler_snapshot != stamp.sampler_snapshot) {
                return nullptr;
            }
            for (u32 i = 0; i < set.count; ++i) {
                const Item& item = set.items[i];
                if (words[i].TextureId() != 0 || words[i].SamplerId() != 0) {
                    if (item.texture == nullptr) {
                        return nullptr;
                    }
                    const auto& texture = texture_at(words[i].TextureId());
                    if (texture.get() != item.texture ||
                        texture->serial != item.texture_serial ||
                        sampler_at(words[i].SamplerId()) != item.sampler_serial) {
                        return nullptr;
                    }
                } else if (item.texture != nullptr) {
                    return nullptr;
                }
            }
            set.stamp = stamp;
        }
        for (u32 i = 0; i < set.count; ++i) {
            const Item& item = set.items[i];
            if (item.texture == nullptr) {
                if (words[i].TextureId() != 0 || words[i].SamplerId() != 0) {
                    return nullptr;
                }
                continue;
            }
            const Storage* const storage = item.texture->storage.get();
            if (storage != item.storage || storage->image_failed ||
                storage->view_epoch != item.view_epoch ||
                storage->current_layout != item.storage_layout ||
                storage->host.format != item.storage_format || is_target(storage)) {
                return nullptr;
            }
        }
        return &set;
    }

    template <typename TextureAt, typename SamplerAt, typename IsTarget>
    void Keep(std::span<const ImageSetWord> words, u64 hash, const ImageSetStamp& stamp,
              const DrawPlan& plan, std::span<const VkDescriptorImageInfo> infos,
              TextureAt&& texture_at, SamplerAt&& sampler_at, IsTarget&& is_target) {
        if (words.empty() || words.size() > MAX_IMAGES || infos.size() != words.size() ||
            plan.bindings.size() > words.size() || plan.images.size() > words.size()) {
            return;
        }
        if (plan.feedback.size() > 1) {
            return;
        }
        const auto* copy = plan.feedback.empty() ? nullptr : &plan.feedback.front();
        if (copy && ((!copy->retype_layers && !copy->retype_row) || copy->level != 0 ||
                     copy->levels != 1 || copy->layer != 0 || copy->layers != 1)) {
            return;
        }
        if (sets.empty()) {
            sets.resize(SETS);
        }
        Set& set = sets[hash % SETS];
        set.count = 0;
        set.placeholder = {};
        size_t next_binding = 0;
        for (size_t i = 0; i < words.size(); ++i) {
            const auto& texture = texture_at(words[i].TextureId());
            const u64 sampler = sampler_at(words[i].SamplerId());
            if (!texture) {
                if (words[i].TextureId() != 0 || words[i].SamplerId() != 0 ||
                    (next_binding < plan.bindings.size() &&
                     plan.bindings[next_binding].index == i)) {
                    return;
                }
                set.items[i] = {
                    .texture = nullptr,
                    .storage = nullptr,
                    .texture_serial = 0,
                    .sampler_serial = 0,
                    .view_epoch = 0,
                    .storage_format = VK_FORMAT_UNDEFINED,
                    .storage_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                };
                continue;
            }
            if (!texture->storage || texture->storage->scale_owner != nullptr ||
                is_target(texture->storage.get()) || next_binding >= plan.bindings.size() ||
                plan.bindings[next_binding].index != i) {
                return;
            }
            const auto& binding = plan.bindings[next_binding];
            if (binding.scratch) {
                if (!copy || set.placeholder.index != MAX_IMAGES || binding.is_image ||
                    binding.index != i || binding.use_index >= plan.images.size() ||
                    texture->storage != copy->source || !copy->scratch_texture ||
                    copy->scratch_texture.get() != binding.texture || !copy->scratch ||
                    copy->scratch_texture->storage != copy->scratch ||
                    plan.images[binding.use_index].storage != copy->scratch.get() ||
                    !infos[i].imageView) {
                    return;
                }
                set.placeholder = {copy->scratch_texture, binding.index,
                                   static_cast<u32>(next_binding), copy->retype_layers,
                                   copy->retype_row};
            } else if (texture.get() != binding.texture) {
                return;
            }
            ++next_binding;
            const Storage& storage = *texture->storage;
            set.items[i] = {
                .texture = texture.get(),
                .storage = &storage,
                .texture_serial = texture->serial,
                .sampler_serial = sampler,
                .view_epoch = storage.view_epoch,
                .storage_format = storage.host.format,
                .storage_layout = storage.current_layout,
            };
        }
        if (next_binding != plan.bindings.size()) {
            return;
        }
        if (copy && set.placeholder.index == MAX_IMAGES) {
            return;
        }
        std::ranges::copy(words, set.words.begin());
        std::ranges::copy(infos, set.infos.begin());
        std::ranges::copy(plan.images, set.images.begin());
        std::ranges::copy(plan.bindings, set.bindings.begin());
        set.tracked_images = plan.tracked_images;
        u32 general = 0;
        for (u32 i = 0; i < words.size(); ++i) {
            if (set.items[i].texture != nullptr &&
                set.items[i].storage_layout == VK_IMAGE_LAYOUT_GENERAL) {
                ++general;
            }
        }
        if (set.placeholder.index != MAX_IMAGES &&
            set.items[set.placeholder.index].storage_layout == VK_IMAGE_LAYOUT_GENERAL) {
            --general;
        }
        set.sampled_in_general = general;
        set.uses = static_cast<u32>(plan.images.size());
        set.binding_count = static_cast<u32>(plan.bindings.size());
        set.stamp = stamp;
        set.hash = hash;
        set.count = static_cast<u32>(words.size());
    }

    [[nodiscard]] static bool Serve(const Set& set, DrawPlan& plan,
                                    std::vector<VkDescriptorImageInfo>& infos) {
        const auto& copy = set.placeholder;
        if (copy.index != MAX_IMAGES) {
            const auto& binding = set.bindings[copy.binding];
            const auto& info = set.infos[copy.index];
            auto scratch = copy.texture.lock();
            if (!scratch || !scratch->storage ||
                scratch->storage.get() != set.images[binding.use_index].storage ||
                scratch->storage->current_layout != info.imageLayout ||
                PlaceholderView(*scratch, binding.key) != info.imageView) {
                return false;
            }
            plan.feedback.push_back({set.items[copy.index].texture->storage, scratch->storage,
                                     std::move(scratch), 0, 1, 0, 1, copy.layers, copy.row});
        }
        plan.RestoreImages(std::span{set.images}.first(set.uses));
        plan.bindings.assign(set.bindings.begin(), set.bindings.begin() + set.binding_count);
        plan.tracked_images |= set.tracked_images;
        infos.assign(set.infos.begin(), set.infos.begin() + set.count);
        for (u32 i = 0; i < set.binding_count; ++i) {
            plan.flight->RetainStorage(set.bindings[i].texture->storage);
        }
        return true;
    }

    [[nodiscard]] static u64 SampledInGeneral(const Set& set) {
        return set.sampled_in_general;
    }

private:
    template <typename Read>
    [[nodiscard]] static u64 Hash(size_t count, Read&& read) {
        u64 hash = 0x9E3779B97F4A7C15ull ^ count;
        for (size_t i = 0; i < count; ++i) {
            const ImageSetWord word = read(i);
            hash = (hash ^ (u64{word.sampler} << 32 | word.texture)) * 0xff51afd7ed558ccdull;
            hash = (hash ^ (hash >> 32) ^ word.shape) * 0xc4ceb9fe1a85ec53ull;
        }
        return hash ^ (hash >> 29);
    }

    std::vector<Set> sets;
};

}
