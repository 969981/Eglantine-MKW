// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <map>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;

class TestEnvironment final : public Shader::Environment {
public:
    explicit TestEnvironment(Shader::Stage stage_) { stage = stage_; }
    u64 ReadInstruction(u32) override { return 0; }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

struct Program {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;

    explicit Program(Shader::Stage stage, std::initializer_list<u32> fragment_reads = {}) {
        program.stage = stage;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                               {{}, IR::AbstractSyntaxNode::Type::Return}};
        program.output_topology = Shader::OutputTopology::TriangleStrip;
        program.output_vertices = 3;
        program.invocations = 1;

        IR::IREmitter ir{block};
        ir.Prologue();
        if (stage == Shader::Stage::Fragment) {
            for (const u32 index : fragment_reads) {
                ir.SetFragColor(0, 0, ir.GetAttribute(IR::Attribute::Generic0X + index * 4));
            }
        } else {
            for (u32 vertex = 0; vertex < 3; ++vertex) {
                const auto copy = [&](IR::Attribute base) {
                    for (u32 element = 0; element < 4; ++element) {
                        ir.SetAttribute(base + element,
                                        ir.GetAttribute(base + element, ir.Imm32(vertex)),
                                        ir.Imm32(0));
                    }
                };
                for (u32 index = 0; index < IR::NUM_GENERICS; ++index) {
                    copy(IR::Attribute::Generic0X + index * 4);
                }
                copy(IR::Attribute::PositionX);
                ir.EmitVertex(ir.Imm32(0));
            }
            ir.EndPrimitive(ir.Imm32(0));
        }
        ir.Epilogue();
        TestEnvironment env{stage};
        Shader::Optimization::CollectShaderInfoPass(env, program);
    }
};

struct Interface {
    u32 inputs{};
    u32 outputs{};
};

Interface CountLocations(IR::Program& program) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::RuntimeInfo runtime{};
    runtime.previous_stage_stores.mask.set();
    runtime.input_topology = Shader::InputTopology::Triangles;
    Shader::Backend::Bindings bindings;
    const auto code = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    std::map<u32, spv::StorageClass> variables;
    std::vector<u32> located;
    for (size_t offset = 5; offset < code.size();) {
        const u32 count = code[offset] >> 16;
        REQUIRE(count > 0);
        REQUIRE(offset + count <= code.size());
        const auto op = static_cast<spv::Op>(code[offset] & 0xffff);
        if (op == spv::Op::OpDecorate && count == 4 &&
            static_cast<spv::Decoration>(code[offset + 2]) == spv::Decoration::Location) {
            located.push_back(code[offset + 1]);
        } else if (op == spv::Op::OpVariable) {
            variables[code[offset + 2]] = static_cast<spv::StorageClass>(code[offset + 3]);
        }
        offset += count;
    }
    Interface result;
    for (const u32 id : located) {
        result.inputs += variables[id] == spv::StorageClass::Input;
        result.outputs += variables[id] == spv::StorageClass::Output;
    }
    return result;
}
}

TEST_CASE("Geometry stages keep only the generics the fragment stage reads",
          "[video_core][spirv][geometry]") {
    Program geometry{Shader::Stage::Geometry};
    SECTION("untrimmed") {
        const Interface found = CountLocations(geometry.program);
        CHECK(found.inputs == 32);
        CHECK(found.outputs == 32);
    }
    SECTION("some generics read") {
        const Program fragment{Shader::Stage::Fragment, {3, 17}};
        Shader::Maxwell::DropUnreadGeometryOutputs(geometry.program, &fragment.program);
        const Interface found = CountLocations(geometry.program);
        CHECK(found.inputs == 2);
        CHECK(found.outputs == 2);
        CHECK(geometry.program.info.stores.Generic(3));
        CHECK(geometry.program.info.stores.Generic(17));
        CHECK(geometry.program.info.stores.AnyComponent(IR::Attribute::PositionX));
    }
    SECTION("no fragment stage") {
        Shader::Maxwell::DropUnreadGeometryOutputs(geometry.program, nullptr);
        const Interface found = CountLocations(geometry.program);
        CHECK(found.inputs == 0);
        CHECK(found.outputs == 0);
        CHECK(geometry.program.info.stores.AnyComponent(IR::Attribute::PositionX));
    }
}

TEST_CASE("Task and mesh output arithmetic keeps the rounding of the guest shader",
          "[video_core][spirv][position][mesh]") {
    for (const Shader::Stage stage : {Shader::Stage::Task, Shader::Stage::Mesh}) {
        Shader::ObjectPool<IR::Inst> pool;
        IR::Block block{pool};
        IR::Program program;
        program.stage = stage;
        program.blocks = {&block};
        program.post_order_blocks = {&block};

        IR::IREmitter ir{block};
        const IR::F32 x{ir.BitCast<IR::F32>(ir.IsbeRead(ir.Imm32(16)))};
        const IR::F32 y{ir.BitCast<IR::F32>(ir.IsbeRead(ir.Imm32(20)))};
        const IR::F32 product{ir.FPMul(x, y)};
        const IR::F32 fused{ir.FPFma(product, y, x)};
        const IR::F32 distance{ir.FPAdd(ir.FPMul(x, x), y)};
        const IR::U1 visible{ir.FPLessThan(distance, y)};
        ir.IsbeWriteAttribute(ir.Imm32(0), ir.BitCast<IR::U32>(fused));
        ir.IsbeWriteMapU8(ir.Imm32(4), IR::U32{ir.Select(visible, ir.Imm32(1), ir.Imm32(0))});

        Shader::Optimization::PrecisePositionPass(program);
        const auto exact = [](const IR::F32& value) {
            return value.InstRecursive()->Flags<IR::FpControl>().no_contraction;
        };
        CHECK(exact(product));
        CHECK(exact(fused));
        CHECK_FALSE(exact(distance));
    }
}

TEST_CASE("Vertex position arithmetic keeps the rounding of the guest shader",
          "[video_core][spirv][position]") {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Shader::Stage::VertexB;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};

    IR::IREmitter ir{block};
    ir.Prologue();
    const IR::F32 x{ir.GetAttribute(IR::Attribute::Generic0X)};
    const IR::F32 y{ir.GetAttribute(IR::Attribute::Generic0Y)};
    const IR::F32 product{ir.FPMul(x, y)};
    const IR::U1 condition{ir.FPLessThan(x, y)};
    const IR::F32 sum{ir.FPAdd(IR::F32{ir.Select(condition, product, y)}, x)};
    const IR::F32 fused{ir.FPFma(sum, y, x)};
    const IR::F32 color{ir.FPAdd(ir.FPMul(x, x), y)};
    ir.SetAttribute(IR::Attribute::PositionX, fused, ir.Imm32(0));
    ir.SetAttribute(IR::Attribute::Generic0X, color, ir.Imm32(0));
    ir.Epilogue();

    Shader::Optimization::PrecisePositionPass(program);
    const auto exact = [](const IR::F32& value) {
        return value.InstRecursive()->Flags<IR::FpControl>().no_contraction;
    };
    CHECK(exact(product));
    CHECK(exact(sum));
    CHECK(exact(fused));
    CHECK_FALSE(exact(color));

    TestEnvironment env{Shader::Stage::VertexB};
    Shader::Optimization::CollectShaderInfoPass(env, program);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings;
    const auto code = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    std::map<u32, u32> built_ins;
    std::vector<u32> invariant;
    u32 no_contraction{};
    for (size_t offset = 5; offset < code.size();) {
        const u32 count = code[offset] >> 16;
        REQUIRE(count > 0);
        REQUIRE(offset + count <= code.size());
        if (static_cast<spv::Op>(code[offset] & 0xffff) == spv::Op::OpDecorate) {
            const auto decoration = static_cast<spv::Decoration>(code[offset + 2]);
            if (decoration == spv::Decoration::NoContraction) {
                ++no_contraction;
            } else if (decoration == spv::Decoration::Invariant) {
                invariant.push_back(code[offset + 1]);
            } else if (decoration == spv::Decoration::BuiltIn) {
                built_ins[code[offset + 1]] = code[offset + 3];
            }
        }
        offset += count;
    }
    CHECK(no_contraction == 3);
    REQUIRE(invariant.size() == 1);
    CHECK(built_ins.at(invariant.front()) == static_cast<u32>(spv::BuiltIn::Position));
}
