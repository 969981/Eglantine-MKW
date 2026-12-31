// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <vector>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ray_traversal.h"

namespace Shader::Backend::SPIRV {
namespace {

namespace Word = RayTraversalWord;
namespace Table = RayTraversalTable;

Id DefineStructureLookup(EmitContext& ctx) {
    const Id function{ctx.OpFunction(ctx.U64, spv::FunctionControlMask::MaskNone,
                                     ctx.TypeFunction(ctx.U64, ctx.U64))};
    const Id address{ctx.OpFunctionParameter(ctx.U64)};
    ctx.AddLabel();
    const Id zero{ctx.Const(0U)};
    const Id index_var{ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, ctx.U32[1]),
                                           spv::StorageClass::Function, zero)};
    const Id count{ctx.Const(Table::MaxBindings)};
    const Id empty{ctx.Constant(ctx.U64, u64{0})};
    const Id header{ctx.OpLabel()};
    const Id check{ctx.OpLabel()};
    const Id body{ctx.OpLabel()};
    const Id found{ctx.OpLabel()};
    const Id next{ctx.OpLabel()};
    const Id merge{ctx.OpLabel()};
    ctx.OpBranch(header);
    ctx.AddLabel(header);
    ctx.OpLoopMerge(merge, next, spv::LoopControlMask::MaskNone);
    ctx.OpBranch(check);
    ctx.AddLabel(check);
    const Id index{ctx.OpLoad(ctx.U32[1], index_var)};
    ctx.OpBranchConditional(ctx.OpULessThan(ctx.U1, index, count), body, merge);
    ctx.AddLabel(body);
    const Id offset{ctx.OpIMul(ctx.U32[1], index, ctx.Const(Table::EntryBytes / 8))};
    const auto entry = [&](u32 element) {
        const Id slot{ctx.OpIAdd(ctx.U32[1], offset, ctx.Const(Table::Offset / 8 + element))};
        const Id pointer{ctx.OpAccessChain(ctx.uniform_types.U32x2, ctx.cbufs[0].U32x2, zero, slot)};
        return ctx.OpBitcast(ctx.U64, ctx.OpLoad(ctx.U32[2], pointer));
    };
    const Id guest{entry(0)};
    const Id match{ctx.OpIEqual(ctx.U1, guest, address)};
    const Id stop{ctx.OpLogicalOr(ctx.U1, match, ctx.OpIEqual(ctx.U1, guest, empty))};
    const Id mismatch{ctx.OpLabel()};
    ctx.OpSelectionMerge(mismatch, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(stop, found, mismatch);
    ctx.AddLabel(found);
    ctx.OpReturnValue(ctx.OpSelect(ctx.U64, match, entry(1), empty));
    ctx.AddLabel(mismatch);
    ctx.OpBranch(next);
    ctx.AddLabel(next);
    ctx.OpStore(index_var, ctx.OpIAdd(ctx.U32[1], index, ctx.Const(1U)));
    ctx.OpBranch(header);
    ctx.AddLabel(merge);
    ctx.OpReturnValue(ctx.Constant(ctx.U64, u64{0}));
    ctx.OpFunctionEnd();
    return function;
}

constexpr u32 NOTHING_FOUND = 0xE0000000U;
constexpr u32 SIGN_BIT = 0x80000000U;

class TraversalFunction {
public:
    TraversalFunction(EmitContext& ctx_, RayTraversal& traversal_, Id query_)
        : ctx{ctx_}, traversal{traversal_}, query{query_} {}

    Id Define(u32 site) {
        const Id function{ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone,
                                         ctx.TypeFunction(ctx.void_id))};
        ctx.AddLabel();
        site_id = ctx.Const(site + 1U);
        Trace();
        ctx.OpReturn();
        ctx.OpFunctionEnd();
        return function;
    }

private:
    Id Pointer(u32 word) {
        return ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::Private, ctx.U32[1]),
                                 traversal.words, ctx.Const(word));
    }

    Id Load(u32 word) {
        return ctx.OpLoad(ctx.U32[1], Pointer(word));
    }

    Id LoadFloat(u32 word) {
        return ctx.OpBitcast(ctx.F32[1], Load(word));
    }

    Id LoadVector(u32 word) {
        return ctx.OpCompositeConstruct(ctx.F32[3], LoadFloat(word), LoadFloat(word + 1U),
                                        LoadFloat(word + 2U));
    }

    void Store(u32 word, Id value) {
        ctx.OpStore(Pointer(word), value);
    }

    Id Replaced(Id result, spv::Op op) {
        traversal.results.emplace_back(result.value, op);
        return result;
    }

    Id Query(Id type, Id intersection, spv::Op op) {
        return Replaced(ctx.OpIAdd(type, query, intersection), op);
    }

    template <typename Then, typename Else>
    void Branch(Id condition, Then&& then_body, Else&& else_body) {
        const Id then_label{ctx.OpLabel()};
        const Id else_label{ctx.OpLabel()};
        const Id merge_label{ctx.OpLabel()};
        ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(condition, then_label, else_label);
        ctx.AddLabel(then_label);
        then_body();
        ctx.OpBranch(merge_label);
        ctx.AddLabel(else_label);
        else_body();
        ctx.OpBranch(merge_label);
        ctx.AddLabel(merge_label);
    }

    void StoreNothing() {
        const Id zero{ctx.Const(0U)};
        for (const u32 word : {Word::Hit, Word::Hit + 1U, Word::Hit + 2U, Word::Instance,
                               Word::Instance + 1U, Word::Instance + 2U, Word::Instance + 3U,
                               Word::StatusWord, Word::StatusWord + 1U, Word::StatusWord + 2U,
                               Word::StatusWord + 3U}) {
            Store(word, zero);
        }
        Store(Word::ActiveSite, zero);
        Store(Word::Hit + 3U, ctx.Const(NOTHING_FOUND));
    }

    Id ShiftedMask(Id word, u32 bit, u32 flag) {
        return ctx.OpSelect(ctx.U32[1],
                            ctx.OpINotEqual(ctx.U1, ctx.OpBitwiseAnd(ctx.U32[1], word,
                                                                    ctx.Const(1U << bit)),
                                            ctx.Const(0U)),
                            ctx.Const(flag), ctx.Const(0U));
    }

    void Initialize(Id address) {
        const Id guest_flags{Load(Word::Flags)};
        Id flags{ShiftedMask(guest_flags, 4U,
                             static_cast<u32>(spv::RayFlagsMask::CullBackFacingTrianglesKHR))};
        flags = ctx.OpBitwiseOr(
            ctx.U32[1], flags,
            ShiftedMask(guest_flags, 5U,
                        static_cast<u32>(spv::RayFlagsMask::CullFrontFacingTrianglesKHR)));
        flags = ctx.OpBitwiseOr(
            ctx.U32[1], flags,
            ShiftedMask(guest_flags, 7U,
                        static_cast<u32>(spv::RayFlagsMask::TerminateOnFirstHitKHR)));
        const Id mask{ctx.OpShiftRightLogical(ctx.U32[1], guest_flags, ctx.Const(24U))};
        const Id structure{Replaced(ctx.OpBitcast(traversal.structure_type, address),
                                    spv::Op::OpConvertUToAccelerationStructureKHR)};
        const Id nearest{ctx.OpFMax(ctx.F32[1], LoadFloat(Word::Origin + 3U), ctx.Const(0.0f))};
        ctx.OpImageWrite(query, structure, flags, static_cast<spv::ImageOperandsMask>(mask.value),
                         LoadVector(Word::Origin), nearest, LoadVector(Word::Direction),
                         LoadFloat(Word::Direction + 3U));
    }

    Id ValidRay(Id address) {
        const Id bound{ctx.OpINotEqual(ctx.U1, address, ctx.Constant(ctx.U64, u64{0}))};
        const auto finite = [&](Id value) {
            return ctx.OpLogicalNot(ctx.U1, ctx.OpLogicalOr(ctx.U1, ctx.OpIsNan(ctx.U1, value),
                                                           ctx.OpIsInf(ctx.U1, value)));
        };
        const Id direction{LoadVector(Word::Direction)};
        const Id extent{ctx.OpDot(ctx.F32[1], direction, direction)};
        const Id moves{ctx.OpLogicalAnd(ctx.U1, finite(extent),
                                        ctx.OpFOrdGreaterThan(ctx.U1, extent, ctx.Const(0.0f)))};
        const Id origin{LoadVector(Word::Origin)};
        const Id position{finite(ctx.OpDot(ctx.F32[1], origin, origin))};
        const Id nearest{ctx.OpFMax(ctx.F32[1], LoadFloat(Word::Origin + 3U), ctx.Const(0.0f))};
        const Id ordered{ctx.OpFOrdLessThanEqual(ctx.U1, nearest,
                                                 LoadFloat(Word::Direction + 3U))};
        const Id cull{ctx.OpBitwiseAnd(ctx.U32[1], Load(Word::Flags), ctx.Const(0x30U))};
        const Id visible{ctx.OpINotEqual(ctx.U1, cull, ctx.Const(0x30U))};
        return ctx.OpLogicalAnd(
            ctx.U1, ctx.OpLogicalAnd(ctx.U1, bound, moves),
            ctx.OpLogicalAnd(ctx.U1, visible, ctx.OpLogicalAnd(ctx.U1, position, ordered)));
    }

    void StoreHit(bool committed) {
        const Id which{ctx.Const(committed ? 1U : 0U)};
        const Id sign{ctx.Const(SIGN_BIT)};
        const Id magnitude{ctx.Const(~SIGN_BIT)};
        const Id distance{Query(ctx.F32[1], which, spv::Op::OpRayQueryGetIntersectionTKHR)};
        const Id instance{
            Query(ctx.S32[1], which, spv::Op::OpRayQueryGetIntersectionInstanceIdKHR)};
        const Id geometry{ctx.OpBitcast(
            ctx.U32[1],
            Query(ctx.S32[1], which, spv::Op::OpRayQueryGetIntersectionGeometryIndexKHR))};
        const Id primitive{ctx.OpBitcast(
            ctx.U32[1],
            Query(ctx.S32[1], which, spv::Op::OpRayQueryGetIntersectionPrimitiveIndexKHR))};
        const Id barycentrics{
            Query(ctx.F32[2], which, spv::Op::OpRayQueryGetIntersectionBarycentricsKHR)};
        const Id front{Query(ctx.U1, which, spv::Op::OpRayQueryGetIntersectionFrontFaceKHR)};

        const Id geometry_bits{ctx.OpIAdd(
            ctx.U32[1],
            ctx.OpBitcast(ctx.U32[1], ctx.OpFindUMsb(ctx.U32[1], geometry)), ctx.Const(1U))};
        const Id nibbles{ctx.OpUMin(
            ctx.U32[1],
            ctx.OpShiftRightLogical(ctx.U32[1],
                                    ctx.OpIAdd(ctx.U32[1], geometry_bits, ctx.Const(3U)),
                                    ctx.Const(2U)),
            ctx.Const(5U))};
        const Id shift{ctx.OpISub(ctx.U32[1], ctx.Const(28U),
                                  ctx.OpShiftLeftLogical(ctx.U32[1], nibbles, ctx.Const(2U)))};
        const Id low_mask{ctx.OpISub(
            ctx.U32[1], ctx.OpShiftLeftLogical(ctx.U32[1], ctx.Const(1U), shift), ctx.Const(1U))};
        Id identity{ctx.OpBitwiseAnd(ctx.U32[1], primitive, low_mask)};
        identity = ctx.OpBitwiseOr(
            ctx.U32[1], identity,
            ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpShiftLeftLogical(ctx.U32[1], geometry, shift),
                             ctx.Const(0x0FFFFFFFU)));
        identity =
            ctx.OpBitwiseOr(ctx.U32[1], identity,
                            ctx.OpShiftLeftLogical(ctx.U32[1], nibbles, ctx.Const(29U)));
        const auto unsigned_bits{[&](Id value) {
            return ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpBitcast(ctx.U32[1], value), magnitude);
        }};
        const Id distance_bits{unsigned_bits(distance)};
        const Id u{unsigned_bits(ctx.OpCompositeExtract(ctx.F32[1], barycentrics, 0U))};
        const Id v{unsigned_bits(ctx.OpCompositeExtract(ctx.F32[1], barycentrics, 1U))};
        const Id zero{ctx.Const(0U)};
        Store(Word::Hit, identity);
        Store(Word::Hit + 1U,
              committed ? distance_bits : ctx.OpBitwiseOr(ctx.U32[1], distance_bits, sign));
        Store(Word::Hit + 2U,
              ctx.OpBitwiseOr(ctx.U32[1], u, ctx.OpSelect(ctx.U32[1], front, zero, sign)));
        Store(Word::Hit + 3U, v);
        Store(Word::ActiveSite, committed ? zero : site_id);
        Store(Word::Instance, zero);
        Store(Word::Instance + 2U, zero);
        Store(Word::Instance + 3U, zero);
        Store(Word::StatusWord + 2U, zero);
        Store(Word::StatusWord + 3U, zero);
        Store(Word::Instance + 1U,
              ctx.OpIAdd(ctx.U32[1], ctx.OpBitcast(ctx.U32[1], instance), ctx.Const(1U)));
        Store(Word::StatusWord, zero);
        Store(Word::StatusWord + 1U, ctx.Const(committed ? 0U : 1U));
        if (!committed) {
            Store(Word::CandidateDistance, distance_bits);
        }
    }

    void Advance() {
        const Id candidate{Replaced(ctx.OpBitcast(ctx.U1, query), spv::Op::OpRayQueryProceedKHR)};
        Branch(
            candidate, [&] { StoreHit(false); },
            [&] {
                const Id type{Query(ctx.U32[1], ctx.Const(1U),
                                    spv::Op::OpRayQueryGetIntersectionTypeKHR)};
                Branch(
                    ctx.OpIEqual(ctx.U1, type, ctx.Const(1U)), [&] { StoreHit(true); },
                    [&] { StoreNothing(); });
            });
    }

    void Trace() {
        Branch(
            ctx.OpINotEqual(ctx.U1, Load(Word::Start), ctx.Const(0U)),
            [&] {
                const Id root{ctx.OpBitcast(ctx.U64,
                                            ctx.OpCompositeConstruct(ctx.U32[2], Load(Word::Root),
                                                                     Load(Word::Root + 1U)))};
                const Id guest{ctx.OpBitwiseAnd(ctx.U64, root,
                                                ctx.Constant(ctx.U64, RayTraversalRootAddressMask))};
                const Id address{ctx.OpFunctionCall(ctx.U64, traversal.lookup, guest)};
                Branch(
                    ValidRay(address),
                    [&] {
                        Initialize(address);
                        Advance();
                    },
                    [&] { StoreNothing(); });
            },
            [&] {
                Branch(
                    ctx.OpIEqual(ctx.U1, Load(Word::ActiveSite), site_id),
                    [&] {
                        const Id accepted{ctx.OpFOrdEqual(ctx.U1, LoadFloat(Word::Direction + 3U),
                                                          LoadFloat(Word::CandidateDistance))};
                        Branch(accepted, [&] { ctx.OpEmitStreamVertex(query); }, [] {});
                        Advance();
                    },
                    [&] { StoreNothing(); });
            });
    }

    EmitContext& ctx;
    RayTraversal& traversal;
    Id query;
    Id site_id{};
};

}

void DefineRayTraversal(EmitContext& ctx, const IR::Program& program) {
    if (!program.info.uses_ray_traversal) {
        return;
    }
    std::vector<u32> sites;
    bool uses_words{};
    for (const IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            const IR::Opcode opcode{inst.GetOpcode()};
            uses_words |= opcode == IR::Opcode::SetRayTraversalWord ||
                          opcode == IR::Opcode::GetRayTraversalWord ||
                          opcode == IR::Opcode::RunRayTraversal;
            if (opcode == IR::Opcode::RunRayTraversal &&
                std::ranges::find(sites, inst.Arg(0).U32()) == sites.end()) {
                sites.push_back(inst.Arg(0).U32());
            }
        }
    }
    if (!uses_words) {
        return;
    }
    RayTraversal& traversal{ctx.ray_traversal.emplace()};
    const bool in_interface{ctx.profile.supported_spirv >= 0x00010400};
    const Id words_type{ctx.TypeArray(ctx.U32[1], ctx.Const(Word::Count))};
    traversal.words =
        ctx.AddGlobalVariable(ctx.TypePointer(spv::StorageClass::Private, words_type),
                              spv::StorageClass::Private, ctx.ConstantNull(words_type));
    if (in_interface) {
        ctx.interfaces.push_back(traversal.words);
    }
    if (sites.empty()) {
        return;
    }
    if (!ctx.profile.support_ray_query || !in_interface || ctx.stage != Stage::Compute ||
        !ctx.profile.support_descriptor_aliasing || !ctx.profile.support_int64) {
        throw NotImplementedException("Native traversal requires compute ray queries");
    }
    ctx.AddExtension("SPV_KHR_ray_query");
    ctx.AddCapability(spv::Capability::RayQueryKHR);
    traversal.query_type = ctx.TypeEvent();
    traversal.structure_type = ctx.TypeQueue();
    traversal.lookup = DefineStructureLookup(ctx);
    for (const u32 site : sites) {
        const Id query{ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Private, traversal.query_type),
            spv::StorageClass::Private)};
        ctx.interfaces.push_back(query);
        traversal.queries.push_back(query);
        const Id function{TraversalFunction{ctx, traversal, query}.Define(site)};
        traversal.functions.emplace_back(site, function);
    }
}

void PatchRayTraversal(std::vector<u32>& code, const RayTraversal& traversal) {
    if (traversal.queries.empty()) {
        return;
    }
    const auto replace{[&](size_t offset, spv::Op op) {
        code[offset] = (code[offset] & 0xFFFF0000U) | static_cast<u32>(op);
    }};
    const auto is_query{[&](u32 id) {
        return std::ranges::any_of(traversal.queries, [id](Id query) { return query.value == id; });
    }};
    for (size_t offset = 5; offset + 1 < code.size();) {
        const u32 word_count{code[offset] >> 16};
        if (word_count == 0 || word_count > code.size() - offset) {
            throw LogicError("Invalid SPIR-V instruction");
        }
        switch (static_cast<spv::Op>(code[offset] & 0xFFFFU)) {
        case spv::Op::OpTypeEvent:
            if (code[offset + 1] == traversal.query_type.value) {
                replace(offset, spv::Op::OpTypeRayQueryKHR);
            }
            break;
        case spv::Op::OpTypeQueue:
            if (code[offset + 1] == traversal.structure_type.value) {
                replace(offset, spv::Op::OpTypeAccelerationStructureKHR);
            }
            break;
        case spv::Op::OpEmitStreamVertex:
            if (is_query(code[offset + 1])) {
                replace(offset, spv::Op::OpRayQueryConfirmIntersectionKHR);
            }
            break;
        case spv::Op::OpImageWrite:
            if (is_query(code[offset + 1])) {
                if (word_count != 9) {
                    throw LogicError("Invalid ray query initialization");
                }
                replace(offset, spv::Op::OpRayQueryInitializeKHR);
            }
            break;
        case spv::Op::OpBitcast:
        case spv::Op::OpIAdd: {
            const auto it{std::ranges::find(traversal.results, code[offset + 2],
                                            &std::pair<u32, spv::Op>::first)};
            if (it != traversal.results.end()) {
                replace(offset, it->second);
            }
            break;
        }
        default:
            break;
        }
        offset += word_count;
    }
}

namespace {

Id WordPointer(EmitContext& ctx, const IR::Value& word) {
    return ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::Private, ctx.U32[1]),
                             ctx.ray_traversal->words, ctx.Const(word.U32()));
}

}

void EmitSetRayTraversalWord(EmitContext& ctx, const IR::Value& word, Id value) {
    ctx.OpStore(WordPointer(ctx, word), value);
}

Id EmitGetRayTraversalWord(EmitContext& ctx, const IR::Value& word) {
    return ctx.OpLoad(ctx.U32[1], WordPointer(ctx, word));
}

void EmitRunRayTraversal(EmitContext& ctx, const IR::Value& site) {
    const auto it{std::ranges::find(ctx.ray_traversal->functions, site.U32(),
                                    &std::pair<u32, Id>::first)};
    ctx.OpFunctionCall(ctx.void_id, it->second);
}

}
