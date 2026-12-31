// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bitset>
#include <unordered_set>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {

namespace {
struct PositionInst {
    IR::Inst* inst;
    IR::Block* block;
    IR::Attribute attr;
};
using PositionInstVector = boost::container::small_vector<PositionInst, 24>;

using BlitAddressOffsets = std::bitset<0x60>;

void NoteBlitAddress(const IR::Inst& inst, BlitAddressOffsets& addresses) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
        break;
    default:
        return;
    }
    const IR::Inst* address = inst.Arg(0).TryInstRecursive();
    if (address && address->GetOpcode() == IR::Opcode::IAdd64 && address->Arg(1).IsImmediate()) {
        address = address->Arg(0).TryInstRecursive();
    }
    if (!address || address->GetOpcode() != IR::Opcode::PackUint2x32) {
        return;
    }
    const auto note = [&](const IR::Value& value) {
        const IR::Inst* word = value.TryInstRecursive();
        if (word && word->GetOpcode() == IR::Opcode::CompositeExtractU32x2) {
            word = word->Arg(0).TryInstRecursive();
        }
        if (!word || (word->GetOpcode() != IR::Opcode::GetCbufU32 &&
                      word->GetOpcode() != IR::Opcode::GetCbufU32x2) ||
            !word->Arg(0).IsImmediate() || word->Arg(0).U32() != 17 ||
            !word->Arg(1).IsImmediate()) {
            return;
        }
        const u32 offset = word->Arg(1).U32();
        if (offset < addresses.size()) {
            addresses.set(offset);
            if (word->GetOpcode() == IR::Opcode::GetCbufU32x2 && offset + 4 < addresses.size()) {
                addresses.set(offset + 4);
            }
        }
    };
    const IR::Value pair = address->Arg(0);
    const IR::Inst* const words = pair.TryInstRecursive();
    if (words && words->GetOpcode() == IR::Opcode::CompositeConstructU32x2) {
        for (size_t i = 0; i < 2; ++i) {
            const IR::Value half = words->Arg(i);
            const IR::Inst* const sum = half.TryInstRecursive();
            if (sum && sum->GetOpcode() == IR::Opcode::IAdd32) {
                note(sum->Arg(0));
                note(sum->Arg(1));
            } else {
                note(half);
            }
        }
    } else {
        note(pair);
    }
}

bool IsFloatBits(const IR::Value& value, int depth) {
    const IR::Inst* const inst = value.TryInstRecursive();
    if (!inst) {
        return false;
    }
    if (inst->GetOpcode() == IR::Opcode::BitCastU32F32) {
        return true;
    }
    if (inst->GetOpcode() != IR::Opcode::Phi || depth == 4) {
        return false;
    }
    for (size_t arg = 0; arg < inst->NumArgs(); ++arg) {
        if (!IsFloatBits(inst->Arg(arg), depth + 1)) {
            return false;
        }
    }
    return true;
}
}

void PrecisePositionPass(IR::Program& program) {
    if (program.stage == Stage::Fragment || program.stage == Stage::Compute) {
        return;
    }
    std::vector<IR::Inst*> pending;
    std::unordered_set<const IR::Inst*> visited;
    const auto visit = [&](const IR::Value& value) {
        IR::Inst* const inst = value.TryInstRecursive();
        if (inst && visited.insert(inst).second) {
            pending.push_back(inst);
        }
    };
    const bool stage_buffer = program.stage == Stage::Task || program.stage == Stage::Mesh;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (stage_buffer && inst.GetOpcode() == IR::Opcode::IsbeWriteAttribute) {
                visit(inst.Arg(1));
                continue;
            }
            if (inst.GetOpcode() != IR::Opcode::SetAttribute) {
                continue;
            }
            const IR::Attribute attr = inst.Arg(0).Attribute();
            if (attr >= IR::Attribute::PositionX && attr <= IR::Attribute::PositionW) {
                visit(inst.Arg(1));
            }
        }
    }
    while (!pending.empty()) {
        IR::Inst* const inst = pending.back();
        pending.pop_back();
        switch (inst->GetOpcode()) {
        case IR::Opcode::FPAdd16:
        case IR::Opcode::FPAdd32:
        case IR::Opcode::FPAdd64:
        case IR::Opcode::FPFma16:
        case IR::Opcode::FPFma32:
        case IR::Opcode::FPFma64:
        case IR::Opcode::FPMul16:
        case IR::Opcode::FPMul32:
        case IR::Opcode::FPMul64: {
            IR::FpControl control = inst->Flags<IR::FpControl>();
            control.no_contraction = true;
            inst->SetFlags(control);
            break;
        }
        default:
            break;
        }
        for (size_t arg = 0; arg < inst->NumArgs(); ++arg) {
            visit(inst->Arg(arg));
        }
    }
}

void PositionPass(Environment& env, IR::Program& program) {
    if (env.ShaderStage() != Stage::VertexB || env.ReadViewportTransformState()) {
        return;
    }

    Info& info{program.info};
    info.uses_render_area = true;

    PositionInstVector to_replace;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::SetAttribute: {
                const IR::Attribute attr{inst.Arg(0).Attribute()};
                switch (attr) {
                case IR::Attribute::PositionX:
                case IR::Attribute::PositionY: {
                    to_replace.push_back(PositionInst{.inst = &inst, .block = block, .attr = attr});
                    break;
                }
                default:
                    break;
                }
                break;
            }
            default:
                break;
            }
        }
    }

    for (PositionInst& position_inst : to_replace) {
        IR::IREmitter ir{*position_inst.block,
                         IR::Block::InstructionList::s_iterator_to(*position_inst.inst)};
        const IR::F32 value(position_inst.inst->Arg(1));
        const IR::F32F64 scale(ir.Imm32(2.f));
        const IR::F32 negative_one{ir.Imm32(-1.f)};
        switch (position_inst.attr) {
        case IR::Attribute::PositionX: {
            position_inst.inst->SetArg(
                1,
                ir.FPFma(value, ir.FPMul(ir.FPRecip(ir.RenderAreaWidth()), scale), negative_one));
            break;
        }
        case IR::Attribute::PositionY: {
            position_inst.inst->SetArg(
                1,
                ir.FPFma(value, ir.FPMul(ir.FPRecip(ir.RenderAreaHeight()), scale), negative_one));
            break;
        }
        default:
            break;
        }
    }
}
void BlitConstantsPass(Environment& env, IR::Program& program) {
    if (env.ShaderStage() != Stage::VertexB && env.ShaderStage() != Stage::Fragment) {
        return;
    }
    const auto in_blit_block = [](u32 offset) {
        return offset < 0x20 || (offset >= 0x30 && offset < 0x4c) || (offset >= 0x50 && offset < 0x60);
    };
    const auto is_nonzero_word = [](u32 offset) {
        return offset < 0x20 || offset == 0x38 || offset == 0x3c || offset == 0x58 || offset == 0x5c;
    };
    bool reads_nonzero_word{};
    const bool nvn = env.IsNvnHleProgram();
    BlitAddressOffsets addresses;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (nvn) {
                NoteBlitAddress(inst, addresses);
            }
            const IR::Opcode opcode{inst.GetOpcode()};
            if ((opcode != IR::Opcode::GetCbufU32 && opcode != IR::Opcode::GetCbufF32 &&
                 opcode != IR::Opcode::GetCbufU32x2) ||
                !inst.Arg(0).IsImmediate() || inst.Arg(0).U32() != 17 || !inst.Arg(1).IsImmediate()) {
                continue;
            }
            const u32 offset{inst.Arg(1).U32()};
            const bool pair{opcode == IR::Opcode::GetCbufU32x2};
            if (!in_blit_block(offset) || (pair && !in_blit_block(offset + 4))) {
                return;
            }
            reads_nonzero_word |= is_nonzero_word(offset) || (pair && is_nonzero_word(offset + 4));
        }
    }
    if (!reads_nonzero_word) {
        return;
    }
    if (env.ShaderStage() == Stage::Fragment && env.IsNativeProgram()) {
        for (IR::Block* const block : program.post_order_blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() != IR::Opcode::BitCastF32U32) {
                    continue;
                }
                const IR::Inst* const arithmetic = inst.Arg(0).TryInstRecursive();
                if (!arithmetic || (arithmetic->GetOpcode() != IR::Opcode::IAdd32 &&
                                    arithmetic->GetOpcode() != IR::Opcode::ISub32)) {
                    continue;
                }
                for (size_t bias_arg = 0; bias_arg < 2; ++bias_arg) {
                    if (bias_arg == 0 && arithmetic->GetOpcode() == IR::Opcode::ISub32) {
                        continue;
                    }
                    const IR::Inst* const bias = arithmetic->Arg(bias_arg).TryInstRecursive();
                    if (!bias || bias->GetOpcode() != IR::Opcode::GetCbufU32 ||
                        !IsFloatBits(arithmetic->Arg(1 - bias_arg), 0) ||
                        !bias->Arg(0).IsImmediate() || bias->Arg(0).U32() != 17 ||
                        !bias->Arg(1).IsImmediate()) {
                        continue;
                    }
                    const u32 offset = bias->Arg(1).U32();
                    if ((offset == 0x10 || offset == 0x14 || offset == 0x18) &&
                        !addresses.test(offset)) {
                        inst.SetArg(0, arithmetic->Arg(1 - bias_arg));
                        break;
                    }
                }
            }
        }
    }
    bool used{};
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            const IR::Opcode opcode{inst.GetOpcode()};
            if (opcode != IR::Opcode::GetCbufU32 && opcode != IR::Opcode::GetCbufF32 &&
                opcode != IR::Opcode::GetCbufU32x2) {
                continue;
            }
            if (!inst.Arg(0).IsImmediate() || inst.Arg(0).U32() != 17 || !inst.Arg(1).IsImmediate()) {
                continue;
            }
            const u32 offset{inst.Arg(1).U32()};
            if (offset >= addresses.size() || addresses.test(offset) ||
                (opcode == IR::Opcode::GetCbufU32x2 &&
                 (offset + 4 >= addresses.size() || addresses.test(offset + 4)))) {
                continue;
            }
            IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
            const IR::F32 width{ir.RenderAreaWidth()};
            const IR::F32 height{ir.RenderAreaHeight()};
            const auto word = [&](u32 offset) -> IR::U32 {
                switch (offset) {
                case 0x0:
                case 0x10:
                    return ir.BitCast<IR::U32>(IR::F32{ir.FPRecip(width)});
                case 0x4:
                case 0x14:
                    return ir.BitCast<IR::U32>(IR::F32{ir.FPRecip(height)});
                case 0x8:
                    return ir.BitCast<IR::U32>(width);
                case 0xc:
                    return ir.BitCast<IR::U32>(height);
                case 0x18:
                case 0x1c:
                case 0x38:
                case 0x3c:
                    return ir.Imm32(0x3f800000U);
                case 0x58:
                    return IR::U32{ir.ConvertFToU(32, ir.FPAdd(width, ir.Imm32(-1.0f)))};
                case 0x5c:
                    return IR::U32{ir.ConvertFToU(32, ir.FPAdd(height, ir.Imm32(-1.0f)))};
                default:
                    return ir.Imm32(0U);
                }
            };
            IR::Value value;
            if (opcode == IR::Opcode::GetCbufU32x2) {
                value = ir.CompositeConstruct(word(offset), word(offset + 4));
            } else if (opcode == IR::Opcode::GetCbufF32) {
                value = ir.BitCast<IR::F32>(word(offset));
            } else {
                value = word(offset);
            }
            inst.ReplaceUsesWith(value);
            used = true;
        }
    }
    if (used) {
        program.info.uses_render_area = true;
    }
}

}
