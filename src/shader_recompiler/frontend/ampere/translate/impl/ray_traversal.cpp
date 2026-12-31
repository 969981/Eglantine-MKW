// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/translate/impl/impl.h"
#include "shader_recompiler/ray_traversal.h"

namespace Shader::Ampere {

void TranslatorVisitor::OpenRayTraversal() {
    ir.SetRayTraversalWord(RayTraversalWord::Start, ir.Imm32(0U));
}

void TranslatorVisitor::StoreRayTraversal(const Instruction& insn) {
    const std::optional<u32> word = RayTraversalStoreWord(insn.Bits(40, 24));
    if (!word) {
        return;
    }
    const u32 a = insn.Bits(32, 8);
    const u32 b = insn.Bits(64, 8);
    const auto source = [&](u32 reg, u32 half) {
        return reg == 255U ? ir.Imm32(0U) : R(reg + half);
    };
    ir.SetRayTraversalWord(*word, source(b, 0U));
    ir.SetRayTraversalWord(*word + 1U, source(b, 1U));
    ir.SetRayTraversalWord(*word + 2U, source(a, 0U));
    ir.SetRayTraversalWord(*word + 3U, source(a, 1U));
    if (*word == RayTraversalWord::Root) {
        ir.SetRayTraversalWord(RayTraversalWord::Start, ir.Imm32(1U));
    }
}

void TranslatorVisitor::LoadRayTraversal(const Instruction& insn) {
    const u32 a = insn.Bits(16, 8);
    const u32 b = insn.Bits(64, 8);
    const std::optional<u32> word = RayTraversalLoadWord(insn.Bits(40, 24));
    const auto load = [&](u32 reg, u32 first) {
        if (reg == 255U) {
            return;
        }
        for (u32 half = 0U; half < 2U; ++half) {
            R(reg + half, word ? ir.GetRayTraversalWord(*word + first + half) : ir.Imm32(0U));
        }
    };
    load(a, 0U);
    load(b, 2U);
}

void TranslatorVisitor::RunRayTraversal(std::span<const Instruction> instructions, u32 index) {
    u32 open = index;
    while (open > 0U && Sm86::OpcodeOf(instructions[open]) != Sm86::Opcode::TTUOPEN) {
        --open;
    }
    const u32 mode = instructions[open].words[1];
    if (mode == RayTraversalMode::Trace) {
        ir.RunRayTraversal(index);
        return;
    }
    if (mode != RayTraversalMode::FetchTriangle) {
        return;
    }
    const IR::U32 low = ir.GetRayTraversalWord(RayTraversalWord::Triangle);
    const IR::U32 high = ir.GetRayTraversalWord(RayTraversalWord::Triangle + 1U);
    const IR::U64 block{ir.PackUint2x32(
        ir.CompositeConstruct(low, ir.BitwiseAnd(high, ir.Imm32(0x1fffffU))))};
    const IR::U32 offset =
        ir.IMul(ir.ShiftRightLogical(high, ir.Imm32(21U)), ir.Imm32(RayTraversalTriangleBytes));
    const IR::U64 address{ir.IAdd(block, IR::U64{ir.UConvert(64, offset)})};
    for (u32 word = 0U; word < RayTraversalTriangleBytes / 4U; ++word) {
        const IR::U64 source{ir.IAdd(address, ir.Imm64(u64{word * 4U}))};
        ir.SetRayTraversalWord(RayTraversalWord::Vertices + word, ir.LoadGlobal32(source));
    }
}

}
