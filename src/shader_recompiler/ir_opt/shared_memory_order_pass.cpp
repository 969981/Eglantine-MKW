// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <iterator>

#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {
enum class Access {
    None,
    Load,
    Store,
    Atomic,
};

[[nodiscard]] Access SharedAccess(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::LoadSharedU8:
    case IR::Opcode::LoadSharedS8:
    case IR::Opcode::LoadSharedU16:
    case IR::Opcode::LoadSharedS16:
    case IR::Opcode::LoadSharedU32:
    case IR::Opcode::LoadSharedU64:
    case IR::Opcode::LoadSharedU128:
        return Access::Load;
    case IR::Opcode::WriteSharedU8:
    case IR::Opcode::WriteSharedU16:
    case IR::Opcode::WriteSharedU32:
    case IR::Opcode::WriteSharedU64:
    case IR::Opcode::WriteSharedU128:
        return Access::Store;
    case IR::Opcode::SharedAtomicIAdd32:
    case IR::Opcode::SharedAtomicSMin32:
    case IR::Opcode::SharedAtomicUMin32:
    case IR::Opcode::SharedAtomicSMax32:
    case IR::Opcode::SharedAtomicUMax32:
    case IR::Opcode::SharedAtomicInc32:
    case IR::Opcode::SharedAtomicDec32:
    case IR::Opcode::SharedAtomicAnd32:
    case IR::Opcode::SharedAtomicOr32:
    case IR::Opcode::SharedAtomicXor32:
    case IR::Opcode::SharedAtomicExchange32:
    case IR::Opcode::SharedAtomicExchange64:
    case IR::Opcode::SharedAtomicExchange32x2:
        return Access::Atomic;
    default:
        return Access::None;
    }
}

void AddBarrierAtEnd(IR::Block& block) {
    auto point{block.Instructions().end()};
    if (!block.empty() && block.back().GetOpcode() == IR::Opcode::ConditionRef) {
        --point;
    }
    block.PrependNewInst(point, IR::Opcode::Barrier);
}
}

void SharedMemoryOrderPass(IR::Program& program) {
    if (program.stage != Stage::Compute) {
        return;
    }
    using Type = IR::AbstractSyntaxNode::Type;
    bool stored{};
    bool atomic_stored{};
    s32 depth{};
    IR::Block* common_block{};
    for (auto node{program.syntax_list.begin()}; node != program.syntax_list.end(); ++node) {
        switch (node->type) {
        case Type::If:
        case Type::Loop:
            ++depth;
            continue;
        case Type::EndIf:
        case Type::Repeat:
            --depth;
            continue;
        case Type::Return:
        case Type::Unreachable:
            return;
        case Type::Break:
            continue;
        case Type::Block:
            break;
        }
        IR::Block& block{*node->data.block};
        const auto next{std::next(node)};
        const bool loop_header{next != program.syntax_list.end() && next->type == Type::Loop};
        const bool common{depth == 0 && !loop_header};
        if (common) {
            common_block = &block;
        }
        for (auto inst{block.begin()}; inst != block.end(); ++inst) {
            if (common && inst->GetOpcode() == IR::Opcode::Barrier) {
                stored = false;
                atomic_stored = false;
                continue;
            }
            const Access access{SharedAccess(inst->GetOpcode())};
            if (access == Access::None) {
                continue;
            }
            const bool reads{access == Access::Load || access == Access::Atomic};
            const bool pending{stored || (atomic_stored && access == Access::Load)};
            if (reads && pending && (common || common_block != nullptr)) {
                if (common) {
                    block.PrependNewInst(inst, IR::Opcode::Barrier);
                } else {
                    AddBarrierAtEnd(*common_block);
                }
                stored = false;
                atomic_stored = false;
            }
            if (access != Access::Load) {
                stored |= access == Access::Store;
                atomic_stored |= access == Access::Atomic;
                if (!common) {
                    common_block = nullptr;
                }
            }
        }
    }
}

}
