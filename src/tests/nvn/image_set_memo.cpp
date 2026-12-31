// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <memory>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/nvn/nvn_image_set_memo.h"
#include "video_core/renderer_vulkan/nvn/nvn_pass_state.h"
#include "video_core/renderer_vulkan/nvn/nvn_vertex_stage.h"

namespace {

using Vulkan::Nvn::DrawPlan;
using Vulkan::Nvn::ImageSetMemo;
using Vulkan::Nvn::ImageSetStamp;
using Vulkan::Nvn::ImageSetWord;
using Vulkan::Nvn::InFlight;
using Vulkan::Nvn::ServedVertexRanges;
using Vulkan::Nvn::Storage;
using Vulkan::Nvn::Texture;

struct Fixture {
    std::unordered_map<u32, std::shared_ptr<Texture>> textures;
    std::unordered_map<u32, u64> samplers{{1, 0x51}, {2, 0x52}};
    std::array<ImageSetWord, 2> words{{{5 | 1u << 20, 0, 1}, {6 | 2u << 20, 0, 1}}};
    ImageSetStamp stamp{10, 20, 30};
    const Storage* target{};
    InFlight flight;
    ImageSetMemo memo;

    Fixture() {
        flight.seq = 10;
        textures[5] = Make(0x105);
        textures[6] = Make(0x106);
    }

    static std::shared_ptr<Texture> Make(u64 serial) {
        auto texture = std::make_shared<Texture>();
        texture->serial = serial;
        texture->storage = std::make_shared<Storage>();
        texture->storage->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        return texture;
    }

    auto TextureAt() {
        return [this](u32 id) -> const std::shared_ptr<Texture>& { return textures[id]; };
    }

    auto SamplerAt() {
        return [this](u32 id) { return samplers[id]; };
    }

    auto IsTarget() {
        return [this](const Storage* storage) { return storage == target; };
    }

    void Keep() {
        DrawPlan plan;
        plan.flight = &flight;
        std::vector<VkDescriptorImageInfo> infos;
        for (const ImageSetWord& word : words) {
            Texture& texture = *textures[word.TextureId()];
            const u32 use =
                plan.UseImage(texture.storage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
            plan.BindImage(static_cast<u32>(infos.size()), use, &texture, {},
                           VK_IMAGE_VIEW_TYPE_2D, false, false);
            infos.push_back({VK_NULL_HANDLE, VK_NULL_HANDLE,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        }
        memo.Keep(words, ImageSetMemo::HashOf(words), stamp, plan, infos, TextureAt(), SamplerAt(),
                  IsTarget());
    }

    const ImageSetMemo::Set* Find() {
        return memo.Find(words, ImageSetMemo::HashOf(words), stamp, TextureAt(), SamplerAt(),
                         IsTarget());
    }
};

}

TEST_CASE("NVN combined slots reproduce live image words in binding order", "[nvn][image-set]") {
    namespace VC = VideoCommon::Nvn;
    using Vulkan::Nvn::CombinedImageReads;
    struct Stage {
        std::array<u64, VC::CombinedHandleSlots> combined{};
    };
    std::array<Stage, VC::ShaderStageCount> stages{};
    VC::DescriptorLayout layout;
    const auto image = [&](VC::ShaderStage stage, u32 index, bool integer) {
        VC::DescriptorBinding binding;
        binding.kind = VC::DescriptorKind::CombinedImageSampler;
        binding.stage = stage;
        binding.texture = {VC::HandleSource::Combined, index};
        binding.is_integer = integer;
        binding.type = integer ? Shader::TextureType::ColorArray2D : Shader::TextureType::Color2D;
        layout.bindings.push_back(binding);
    };
    image(VC::ShaderStage::Vertex, 0, false);
    layout.bindings.emplace_back();
    image(VC::ShaderStage::Fragment, 0, true);
    image(VC::ShaderStage::Mesh, VC::CombinedHandleSlots - 1, false);
    image(VC::ShaderStage::Fragment, 0, false);
    const auto reads = CombinedImageReads::From(layout);
    REQUIRE(reads.count == 4);
    CHECK(reads.trailing == 3);
    CHECK(reads.Pending(layout.bindings, false).size() == layout.bindings.size());
    const auto pending = reads.Pending(layout.bindings, true);
    REQUIRE(pending.size() == 2);
    CHECK(pending.back().kind == VC::DescriptorKind::UniformBuffer);
    std::vector<ImageSetWord> words(10, ImageSetWord{1, 2, 3});
    const auto compare = [&] {
        std::vector<ImageSetWord> expected;
        for (const auto& binding : layout.bindings) {
            if (binding.kind != VC::DescriptorKind::CombinedImageSampler) {
                continue;
            }
            const auto ref = VC::HandleElement(binding.texture, 0);
            const u32 stage = static_cast<u32>(binding.stage);
            const u32 shape = ImageSetWord::ShapeOf(static_cast<u32>(binding.type), binding.count,
                                                    binding.is_integer, false);
            const u32 handle = static_cast<u32>(stages[stage].combined[ref.slot]);
            expected.push_back({handle, 0, shape});
        }
        const u64 hash = ImageSetMemo::ReadCombined(reads, stages, words);
        CHECK(words == expected);
        CHECK(hash == ImageSetMemo::HashOf(expected));
    };
    compare();
    stages[0].combined[0] = 0x1357'9bdf'abc0'1234ull;
    stages[1].combined[0] = 0x2220'0042;
    stages.back().combined.back() = 0x1110'0043;
    compare();
    stages[1].combined[0] = 0;
    compare();
}

TEST_CASE("NVN combined slots reject an irregular image", "[nvn][image-set]") {
    namespace VC = VideoCommon::Nvn;
    using Vulkan::Nvn::CombinedImageReads;
    VC::DescriptorBinding image;
    image.kind = VC::DescriptorKind::CombinedImageSampler;
    image.texture.source = VC::HandleSource::Combined;
    VC::DescriptorLayout layout;
    layout.bindings.assign(ImageSetMemo::MAX_IMAGES, image);
    const auto full = CombinedImageReads::From(layout);
    REQUIRE(full.count == ImageSetMemo::MAX_IMAGES);
    CHECK(full.trailing == full.count);
    CHECK(full.Pending(layout.bindings, true).empty());
    auto& last = layout.bindings.back();
    SECTION("storage") {
        last.kind = VC::DescriptorKind::StorageImage;
    }
    SECTION("uniform") {
        last.texture.source = VC::HandleSource::UniformBuffer;
    }
    SECTION("program") {
        last.texture.source = VC::HandleSource::Program;
    }
    SECTION("split sampler") {
        last.sampler.source = VC::HandleSource::SeparateSampler;
    }
    SECTION("stage out of range") {
        last.stage = static_cast<VC::ShaderStage>(VC::ShaderStageCount);
    }
    SECTION("slot out of range") {
        last.texture.slot = VC::CombinedHandleSlots;
    }
    SECTION("empty image binding") {
        last.count = 0;
    }
    SECTION("array") {
        layout.bindings.resize(2);
        layout.bindings.back().count = 2;
    }
    SECTION("too many images") {
        layout.bindings.push_back(image);
    }
    SECTION("unsupported binding") {
        last.supported = false;
    }
    SECTION("unknown texture type") {
        last.type = static_cast<Shader::TextureType>(Shader::NUM_TEXTURE_TYPES);
    }
    const auto reads = CombinedImageReads::From(layout);
    CHECK(reads.count == 0);
    CHECK(reads.trailing == 0);
    CHECK(reads.Pending(layout.bindings, true).size() == layout.bindings.size());
}

TEST_CASE("NVN texture table: live entries keep their original handle words",
          "[nvn][table-words]") {
    constexpr u32 first = 5 | 1u << 20;
    constexpr u32 last = 6 | 2u << 20;
    std::array<u32, 5> words{first, 0xAAAA'AAAA, 0, 0xBBBB'BBBB, last};
    Vulkan::Nvn::HandleTableMemo memo;
    Vulkan::Nvn::HandleTableMemo::Key key{0x1000, 3, 8, 0};
    ImageSetStamp stamp{10, 20, 30};
    u32 reads = 0;
    bool use_last = true;
    const auto read = [&]() {
        const std::span<const u8> bytes{reinterpret_cast<const u8*>(words.data()), sizeof(words)};
        return memo.Filled(key, stamp, bytes, [&](u32 word) {
            ++reads;
            return word == 0 || (!use_last && word == last);
        });
    };
    const auto initial = read();
    REQUIRE(initial.size() == 2);
    CHECK(initial[0].index == 0);
    CHECK(initial[0].word == first);
    CHECK(initial[1].index == 2);
    CHECK(initial[1].word == last);
    CHECK(reads == 3);
    REQUIRE(read().size() == 2);
    CHECK(reads == 3);

    SECTION("the texture stays but the sampler changes") {
        words[0] = 5 | 9u << 20;
        const auto changed = read();
        REQUIRE(changed.size() == 2);
        CHECK(changed[0].word == words[0]);
        CHECK(changed[1].word == last);
        CHECK(reads == 6);
    }
    SECTION("an empty slot becomes live and a live slot becomes empty") {
        words[0] = 0;
        words[2] = first;
        const auto moved = read();
        REQUIRE(moved.size() == 2);
        CHECK(moved[0].index == 1);
        CHECK(moved[0].word == first);
        CHECK(moved[1].index == 2);
        CHECK(moved[1].word == last);
    }
    SECTION("the texture pool changes with the same bytes") {
        use_last = false;
        ++stamp.textures;
        const auto changed = read();
        REQUIRE(changed.size() == 1);
        CHECK(changed[0].index == 0);
        CHECK(changed[0].word == first);
    }
    SECTION("a new pool base requires a lookup") {
        ++key.texture_base;
        REQUIRE(read().size() == 2);
        CHECK(reads == 6);
    }
}

TEST_CASE("NVN image set memo: a remembered set gives the same plan", "[nvn]") {
    Fixture f;
    CHECK(f.Find() == nullptr);
    f.Keep();
    const ImageSetMemo::Set* const set = f.Find();
    REQUIRE(set != nullptr);

    InFlight next;
    next.seq = 11;
    DrawPlan plan;
    plan.flight = &next;
    std::vector<VkDescriptorImageInfo> infos;
    REQUIRE(ImageSetMemo::Serve(*set, plan, infos));
    REQUIRE(plan.images.size() == 2);
    REQUIRE(plan.bindings.size() == 2);
    CHECK(infos.size() == 2);
    CHECK(plan.images[0].storage == f.textures[5]->storage.get());
    CHECK(plan.bindings[1].texture == f.textures[6].get());
    CHECK(next.touched.size() == 2);
    CHECK(plan.UseImage(f.textures[6]->storage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true) ==
          1);
    CHECK(plan.images.size() == 2);
}

TEST_CASE("NVN image set memo rebuilds storage links when bindless images follow a hit",
          "[nvn][image-set]") {
    Fixture f;
    f.Keep();
    const auto* set = f.Find();
    REQUIRE(set != nullptr);
    DrawPlan plan;
    std::vector<VkDescriptorImageInfo> infos;
    const auto extra = Fixture::Make(0x107);
    constexpr auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    REQUIRE(plan.UseImage(extra->storage, sampled, true) == 0);
    plan.Clear();
    plan.flight = &f.flight;
    REQUIRE(ImageSetMemo::Serve(*set, plan, infos));
    REQUIRE(plan.images.size() == 2);
    CHECK_FALSE(plan.image_heads_ready);
    REQUIRE(plan.UseImage(extra->storage, sampled, true) == 2);
    plan.images_resolved = true;
    CHECK(plan.UseImage(f.textures[5]->storage, VK_IMAGE_LAYOUT_GENERAL, true) == 0);
    CHECK_FALSE(plan.images_resolved);
    CHECK(plan.images[0].layout == VK_IMAGE_LAYOUT_GENERAL);
    CHECK(plan.UseImage(f.textures[6]->storage, sampled, true) == 1);
    CHECK(plan.UseImage(extra->storage, sampled, true) == 2);
    CHECK(plan.images.size() == 3);
    plan.Clear();
    CHECK(plan.UseImage(f.textures[6]->storage, sampled, true) == 0);
    CHECK(plan.images.size() == 1);
}

TEST_CASE("NVN image set memo restores the copy request for a typed placeholder",
          "[nvn][image-set]") {
    Fixture f;
    using Vulkan::Nvn::ViewKey;
    constexpr auto layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const ViewKey key{.format = VK_FORMAT_R8G8B8A8_UNORM,
                      .type = VK_IMAGE_VIEW_TYPE_CUBE,
                      .levels = 1,
                      .layers = 6};
    const auto view = std::bit_cast<VkImageView>(u64{0x123});
    const auto source = f.textures[5]->storage;
    auto scratch = Fixture::Make(0x700);
    scratch->storage->host.format = key.format;
    REQUIRE_FALSE(ImageSetMemo::PlaceholderView(*scratch, key));
    scratch->descriptor.view = view;
    scratch->descriptor.epoch = scratch->storage->view_epoch;
    REQUIRE(ImageSetMemo::PlaceholderView(*scratch, key) == view);
    const auto keep = [&](u32 layers) {
        DrawPlan plan;
        plan.flight = &f.flight;
        plan.feedback.push_back({source, scratch->storage, scratch, 0, 1, 0, 1, layers, false});
        const auto index = plan.UseImage(scratch->storage, layout);
        plan.BindImage(0, index, scratch.get(), key, key.type, false, true);
        auto& other = *f.textures[6];
        const auto sample = plan.UseImage(other.storage, layout, true);
        plan.BindImage(1, sample, &other, {}, VK_IMAGE_VIEW_TYPE_2D, false, false);
        const std::array<VkDescriptorImageInfo, 2> infos{{
            {VK_NULL_HANDLE, view, layout},
            {VK_NULL_HANDLE, VK_NULL_HANDLE, layout},
        }};
        f.memo.Keep(f.words, ImageSetMemo::HashOf(f.words), f.stamp, plan, infos, f.TextureAt(),
                    f.SamplerAt(), f.IsTarget());
    };
    keep(0);
    CHECK(f.Find() == nullptr);
    keep(6);
    const auto* set = f.Find();
    REQUIRE(set != nullptr);
    InFlight next;
    next.seq = 11;
    DrawPlan plan;
    plan.flight = &next;
    std::vector<VkDescriptorImageInfo> infos;
    const auto reject = [&] {
        CHECK_FALSE(ImageSetMemo::Serve(*set, plan, infos));
        CHECK(plan.feedback.empty());
        CHECK(plan.images.empty());
        CHECK(plan.bindings.empty());
        CHECK(next.touched.empty());
        CHECK(infos.empty());
    };
    SECTION("a write still goes through normal feedback checks") {
        Vulkan::Nvn::FeedbackSnapshot<Storage> copied;
        const Vulkan::Nvn::SubresourceSpan slice{0, 1, 0, 1};
        copied.Record(source, &f, 1, slice, source->content_gen);
        REQUIRE(copied.HoldsContents(source, &f, source->content_gen, slice));
        ++source->content_gen;
        REQUIRE(ImageSetMemo::Serve(*set, plan, infos));
        REQUIRE(plan.feedback.size() == 1);
        const auto& copy = plan.feedback.front();
        REQUIRE(copy.source == source);
        CHECK_FALSE(copied.HoldsContents(copy.source, &f, copy.source->content_gen, slice));
        CHECK(copy.scratch == scratch->storage);
        CHECK(copy.scratch_texture == scratch);
        CHECK(copy.retype_layers == 6);
        CHECK_FALSE(copy.retype_row);
        REQUIRE(plan.bindings.size() == 2);
        CHECK(plan.bindings[0].texture == scratch.get());
        CHECK(plan.bindings[1].texture == f.textures[6].get());
        REQUIRE(next.touched.size() == 2);
        CHECK(next.touched[0] == scratch->storage);
        CHECK(next.touched[1] == f.textures[6]->storage);
        REQUIRE(infos.size() == 2);
        CHECK(infos[0].imageView == view);
    }
    SECTION("a source now bound as an attachment fails lookup") {
        f.target = source.get();
        CHECK(f.Find() == nullptr);
    }
    SECTION("source replaced in the texture pool") {
        f.textures[5] = Fixture::Make(0x205);
        ++f.stamp.textures;
        CHECK(f.Find() == nullptr);
    }
    SECTION("scratch trimmed between draws") {
        const std::weak_ptr<Texture> weak = scratch;
        scratch.reset();
        REQUIRE(weak.expired());
        reject();
    }
    SECTION("view invalidated between draws") {
        ++scratch->storage->view_epoch;
        reject();
    }
    SECTION("scratch in another layout") {
        scratch->storage->current_layout = VK_IMAGE_LAYOUT_GENERAL;
        reject();
    }
    SECTION("view replaced between draws") {
        scratch->descriptor.view = std::bit_cast<VkImageView>(u64{0x124});
        reject();
    }
    SECTION("scratch format changed") {
        scratch->storage->host.format = VK_FORMAT_R8G8B8A8_SRGB;
        reject();
    }
}

TEST_CASE("NVN image set memo: a changed texture table entry is noticed", "[nvn]") {
    Fixture f;
    f.Keep();
    f.stamp.submission = 11;
    CHECK(f.Find() != nullptr);
    f.textures[6] = Fixture::Make(0x206);
    f.stamp.submission = 12;
    CHECK(f.Find() == nullptr);
    f.textures[6].reset();
    f.stamp.textures = 21;
    CHECK(f.Find() == nullptr);
}

TEST_CASE("NVN image set memo: a changed sampler table entry is noticed", "[nvn]") {
    Fixture f;
    f.Keep();
    f.samplers[2] = 0x62;
    f.stamp.submission = 11;
    CHECK(f.Find() == nullptr);
    f.samplers[2] = 0x52;
    CHECK(f.Find() != nullptr);
    f.stamp.samplers = 31;
    CHECK(f.Find() == nullptr);
}

TEST_CASE("NVN image set memo: a changed image layout is noticed", "[nvn]") {
    Fixture f;
    f.Keep();
    REQUIRE(f.Find() != nullptr);
    f.textures[5]->storage->current_layout = VK_IMAGE_LAYOUT_GENERAL;
    CHECK(f.Find() == nullptr);
}

TEST_CASE("NVN image set memo: a recreated image is noticed", "[nvn]") {
    Fixture f;
    f.Keep();
    REQUIRE(f.Find() != nullptr);
    ++f.textures[5]->storage->view_epoch;
    CHECK(f.Find() == nullptr);
    f.Keep();
    REQUIRE(f.Find() != nullptr);
    f.textures[5]->storage->image_failed = true;
    CHECK(f.Find() == nullptr);
}

TEST_CASE("NVN image set memo: a render target is never served or kept", "[nvn]") {
    Fixture f;
    f.Keep();
    REQUIRE(f.Find() != nullptr);
    f.target = f.textures[6]->storage.get();
    CHECK(f.Find() == nullptr);
    Fixture g;
    g.target = g.textures[6]->storage.get();
    g.Keep();
    g.target = nullptr;
    CHECK(g.Find() == nullptr);
}

TEST_CASE("NVN image set memo: another shader shape is another set", "[nvn]") {
    Fixture f;
    f.Keep();
    f.words[0].shape = 2;
    CHECK(f.Find() == nullptr);
}

TEST_CASE("NVN vertex staging: a served range counts for its own scan only", "[nvn]") {
    ServedVertexRanges served;
    CHECK_FALSE(served.Contains({0x1000, 64}));
    served.Note({0x1000, 64});
    CHECK(served.Contains({0x1000, 64}));
    CHECK(served.Contains({0x1000, 32}));
    CHECK_FALSE(served.Contains({0x1000, 65}));
    CHECK_FALSE(served.Contains({0x1010, 16}));
    served.NextScan();
    CHECK_FALSE(served.Contains({0x1000, 64}));
}

TEST_CASE("NVN image set memo serves empty and bound entries together", "[nvn][image-set]") {
    Fixture f;
    const std::array<ImageSetWord, 2> words{{{5 | 1u << 20, 0, 1}, {0, 0, 1}}};
    DrawPlan plan;
    plan.flight = &f.flight;
    Texture& texture = *f.textures[5];
    const auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const u32 use = plan.UseImage(texture.storage, sampled, true);
    plan.BindImage(0, use, &texture, {}, VK_IMAGE_VIEW_TYPE_2D, false, false);
    const std::array<VkDescriptorImageInfo, 2> infos{{
        {VK_NULL_HANDLE, VK_NULL_HANDLE, sampled},
        {VK_NULL_HANDLE, VK_NULL_HANDLE, sampled},
    }};
    f.memo.Keep(words, ImageSetMemo::HashOf(words), f.stamp, plan, infos, f.TextureAt(),
                f.SamplerAt(), f.IsTarget());
    const ImageSetMemo::Set* const set =
        f.memo.Find(words, ImageSetMemo::HashOf(words), f.stamp, f.TextureAt(), f.SamplerAt(),
                    f.IsTarget());
    REQUIRE(set != nullptr);
    InFlight next;
    next.seq = 11;
    DrawPlan served;
    served.flight = &next;
    std::vector<VkDescriptorImageInfo> served_infos;
    REQUIRE(ImageSetMemo::Serve(*set, served, served_infos));
    REQUIRE(served.images.size() == 1);
    REQUIRE(served.bindings.size() == 1);
    CHECK(served.bindings[0].index == 0);
    REQUIRE(served_infos.size() == 2);
    CHECK(next.touched.size() == 1);
    CHECK(next.touched[0] == texture.storage);
    CHECK(f.memo.Find(words, ImageSetMemo::HashOf(words), {10, 21, 31}, f.TextureAt(),
                      f.SamplerAt(), f.IsTarget()) == nullptr);
    f.textures[5].reset();
    CHECK(f.memo.Find(words, ImageSetMemo::HashOf(words), {10, 21, 30}, f.TextureAt(),
                      f.SamplerAt(), f.IsTarget()) == nullptr);
}
