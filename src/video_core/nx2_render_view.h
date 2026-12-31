// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from https://github.com/zortos293/Lichii/blob/main/src/video_core/nx2_render_view.h

#pragma once

#include <array>
#include <bitset>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"

namespace VideoCommon::Nx2RenderView {

using Maxwell3D = Tegra::Engines::Maxwell3D;
using Flags = Maxwell3D::DirtyState::Flags;
inline constexpr u32 NumRegs = Maxwell3D::Regs::NUM_REGS;

[[nodiscard]] bool Enabled();
[[nodiscard]] bool VerifyAll();
void SetEnabledForTest(std::optional<bool> on);

enum class Check : u32 {
    ViewWords,
    ViewFlags,
    ViewDraw,
    ViewPools,
    ViewValues,
    BuildPipeline,
    BuildImageViews,
    BuildDynamic,
    BuildDescriptors,
    BuildRenderTargets,
    Count,
};

void Note(Check check, std::string_view detail);
[[nodiscard]] u64 Noted(Check check);
[[nodiscard]] u64 Compared();
void ResetForTest();

[[nodiscard]] bool Watched(u32 index);
[[nodiscard]] const Flags& Forwarded();
[[nodiscard]] bool ClearUnlendEligible(const Maxwell3D::Regs& regs);

struct RegPair {
    u32 index;
    u32 value;
};

struct DrawValues {
    Maxwell3D::Regs::PrimitiveTopology topology{};
    Maxwell3D::DrawManager::DrawMode draw_mode{};
    u32 draw_indexed{};
    u32 draw_element_count{};
    u32 base_index{};
    Maxwell3D::Regs::VertexBuffer vertex_buffer{};
    Maxwell3D::Regs::IndexBuffer index_buffer{};
    u32 base_instance{};
    u32 instance_count{};
    u32 drawn_instances{};
};

struct BindValue {
    u8 stage;
    u8 slot;
    u8 enabled;
    u32 size;
    GPUVAddr address;
};

struct EngineValues {
    Maxwell3D::EngineHint engine_state{};
    bool native{};

    bool operator==(const EngineValues&) const = default;
};

struct Packet {
    Packet() {}

    std::vector<u32> seed;
    boost::container::small_vector<RegPair, 32> words;
    boost::container::small_vector<BindValue, 8> binds;
    Flags consumed;
    Flags raised;
    Flags cleared;
    DrawValues draw;
    EngineValues values;
    bool has_values{};
};

void Apply(Maxwell3D& view, const Packet& packet);

inline constexpr std::array<u64, NumRegs / 64> WatchMask = [] {
    std::array<u64, NumRegs / 64> mask{};
    mask.fill(~u64{0});
    const auto unwatch = [&mask](u32 first, u32 count) {
        for (u32 i = first; i < first + count && i < NumRegs; ++i) {
            mask[i / 64] &= ~(u64{1} << (i % 64));
        }
    };
    unwatch(MAXWELL3D_REG_INDEX(const_buffer.offset), 1);
    unwatch(MAXWELL3D_REG_INDEX(const_buffer.buffer), Maxwell3D::Regs::NumCBData);
    unwatch(MAXWELL3D_REG_INDEX(falcon), 32);
    unwatch(MAXWELL3D_REG_INDEX(shadow_scratch), 0x100);
    return mask;
}();

inline constexpr std::array<u64, NumRegs / 64> KeyMask = [] {
    std::array<u64, NumRegs / 64> mask = WatchMask;
    const auto unset = [&mask](u32 first, u32 count) {
        for (u32 i = first; i < first + count; ++i) {
            mask[i / 64] &= ~(u64{1} << (i % 64));
        }
    };
    unset(MAXWELL3D_REG_INDEX(draw), sizeof(Maxwell3D::Regs::Draw) / sizeof(u32));
    unset(MAXWELL3D_REG_INDEX(vertex_buffer), sizeof(Maxwell3D::Regs::VertexBuffer) / sizeof(u32));
    unset(MAXWELL3D_REG_INDEX(index_buffer), sizeof(Maxwell3D::Regs::IndexBuffer) / sizeof(u32));
    unset(MAXWELL3D_REG_INDEX(vertex_id_base), 1);
    unset(MAXWELL3D_REG_INDEX(global_base_vertex_index), 1);
    unset(MAXWELL3D_REG_INDEX(global_base_instance_index), 1);
    unset(MAXWELL3D_REG_INDEX(const_buffer.size), 3);
    return mask;
}();

using KeyMaskArray = std::array<u64, NumRegs / 64>;

class Writes {
public:
    explicit Writes(Maxwell3D& engine);
    ~Writes();

    void SetKeyMask(const KeyMaskArray& mask) noexcept {
        key_mask = mask;
        key_words_written = true;
    }

    void Note(u32 index) noexcept {
        if (index < NumRegs) {
            const u32 word = index >> 6;
            const u64 bit = u64{1} << (index & 63);
            const u64 masked = WatchMask[word] & bit;
            if (masked != 0) {
                dirty[word] |= masked;
                dirty_words_mask |= u64{1} << word;
                key_dirty |= key_mask[word] & bit;
            }
        }
    }

    template <typename Range>
    void NoteUncheckedBatch(const Range& writes) noexcept {
        u64 words_mask = dirty_words_mask;
        u64 key = key_dirty;
        for (const u64 write : writes) {
            const u32 index = static_cast<u32>(write);
            const u32 word = index >> 6;
            const u64 bit = u64{1} << (index & 63);
            const u64 masked = WatchMask[word] & bit;
            if (masked != 0) {
                dirty[word] |= masked;
                words_mask |= u64{1} << word;
                key |= key_mask[word] & bit;
            }
        }
        dirty_words_mask = words_mask;
        key_dirty = key;
    }

    void NoteUncheckedInto(u32 index, u64& words_mask, u64& key) noexcept {
        const u32 word = index >> 6;
        const u64 bit = u64{1} << (index & 63);
        const u64 masked = WatchMask[word] & bit;
        if (masked != 0) {
            dirty[word] |= masked;
            words_mask |= u64{1} << word;
            key |= key_mask[word] & bit;
        }
    }

    [[nodiscard]] u64 DirtyWordsMask() const noexcept {
        return dirty_words_mask;
    }
    [[nodiscard]] u64 KeyDirty() const noexcept {
        return key_dirty;
    }
    void CommitNoted(u64 words_mask, u64 key) noexcept {
        dirty_words_mask = words_mask;
        key_dirty = key;
    }

    void NoteBind(size_t stage, u32 slot) noexcept;

    [[nodiscard]] Packet Pack(Maxwell3D& engine, bool events = false);
    void PackInto(Maxwell3D& engine, bool events, Packet& packet);
    void DrawDone(const Maxwell3D& engine);

    [[nodiscard]] bool KeyWordsWritten(Maxwell3D& engine) const;
    void KeyWordsSeen() noexcept {
        key_words_written = false;
    }

    [[nodiscard]] Maxwell3D& View() {
        return *view;
    }

private:
    std::unique_ptr<Maxwell3D> view;
    static_assert(NumRegs / 64 <= 64);
    std::array<u64, NumRegs / 64> dirty{};
    KeyMaskArray key_mask{KeyMask};
    u64 dirty_words_mask{};
    u64 key_dirty{};
    std::array<u64, 2> binds{};
    Flags after;
    Flags consumed;
    EngineValues sent;
    std::vector<u32> hle_sent;
    bool seeded{};
    bool key_words_written{true};
};

void NoteWrite(Writes& writes, u32 index) noexcept;

bool Compare(Maxwell3D& view, Maxwell3D& engine);

class DrawCheck {
public:
    explicit DrawCheck(Maxwell3D& engine, bool verify = false);
    ~DrawCheck();

    DrawCheck(const DrawCheck&) = delete;
    DrawCheck& operator=(const DrawCheck&) = delete;

    [[nodiscard]] Maxwell3D* View() const {
        return compared ? &writes->View() : nullptr;
    }
    [[nodiscard]] bool Differed() const {
        return differed;
    }

private:
    Maxwell3D* engine{};
    Writes* writes{};
    bool compared{};
    bool differed{};
};

void LogCounts(std::string_view when);

}
