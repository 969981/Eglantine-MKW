// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <iterator>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
using Type = IR::AbstractSyntaxNode::Type;

struct Kernel {
    Shader::ObjectPool<IR::Inst> pool;
    std::vector<std::unique_ptr<IR::Block>> blocks;
    IR::Program program;

    Kernel() {
        program.stage = Shader::Stage::Compute;
    }

    IR::Block& Block() {
        blocks.push_back(std::make_unique<IR::Block>(pool));
        IR::AbstractSyntaxNode node{};
        node.type = Type::Block;
        node.data.block = blocks.back().get();
        program.syntax_list.push_back(node);
        return *blocks.back();
    }

    void Node(Type type) {
        IR::AbstractSyntaxNode node{};
        node.type = type;
        program.syntax_list.push_back(node);
    }

    IR::Block& Store() {
        IR::Block& block{Block()};
        IR::IREmitter ir{block};
        ir.WriteShared(32, ir.Imm32(0), ir.Imm32(1));
        return block;
    }

    IR::Block& Load() {
        IR::Block& block{Block()};
        IR::IREmitter ir{block};
        (void)ir.LoadShared(32, false, ir.Imm32(4));
        return block;
    }

    IR::Block& Condition() {
        IR::Block& block{Block()};
        IR::IREmitter ir{block};
        (void)ir.ConditionRef(ir.Imm1(true));
        return block;
    }
};

size_t Barriers(IR::Block& block) {
    return static_cast<size_t>(
        std::ranges::count_if(block.Instructions(), [](const IR::Inst& inst) {
            return inst.GetOpcode() == IR::Opcode::Barrier;
        }));
}
}

TEST_CASE("Shared memory steps of one warp stay in order", "[video_core][shared-memory-order]") {
    Kernel kernel;
    kernel.Condition();
    kernel.Node(Type::If);
    IR::Block& first_store{kernel.Store()};
    kernel.Node(Type::EndIf);
    IR::Block& between{kernel.Condition()};
    kernel.Node(Type::If);
    IR::Block& load{kernel.Load()};
    kernel.Node(Type::EndIf);
    IR::Block& after{kernel.Load()};
    kernel.Node(Type::Return);

    Shader::Optimization::SharedMemoryOrderPass(kernel.program);
    CHECK(Barriers(first_store) == 0);
    REQUIRE(Barriers(between) == 1);
    CHECK(between.back().GetOpcode() == IR::Opcode::ConditionRef);
    CHECK(std::prev(between.end(), 2)->GetOpcode() == IR::Opcode::Barrier);
    CHECK(Barriers(load) == 0);
    CHECK(Barriers(after) == 0);
}

TEST_CASE("Shared memory order keeps barriers the program has",
          "[video_core][shared-memory-order]") {
    Kernel kernel;
    IR::Block& block{kernel.Store()};
    IR::IREmitter ir{block};
    SECTION("no barrier") {
        (void)ir.LoadShared(32, false, ir.Imm32(4));
        Shader::Optimization::SharedMemoryOrderPass(kernel.program);
        REQUIRE(Barriers(block) == 1);
        CHECK(std::next(block.begin())->GetOpcode() == IR::Opcode::Barrier);
    }
    SECTION("own barrier") {
        ir.Barrier();
        (void)ir.LoadShared(32, false, ir.Imm32(4));
        Shader::Optimization::SharedMemoryOrderPass(kernel.program);
        CHECK(Barriers(block) == 1);
    }
    SECTION("atomics after each other") {
        ir.Barrier();
        (void)ir.SharedAtomicUMax(ir.Imm32(0), ir.Imm32(1));
        (void)ir.SharedAtomicUMax(ir.Imm32(0), ir.Imm32(2));
        Shader::Optimization::SharedMemoryOrderPass(kernel.program);
        CHECK(Barriers(block) == 1);
    }
    SECTION("other stages") {
        (void)ir.LoadShared(32, false, ir.Imm32(4));
        kernel.program.stage = Shader::Stage::Mesh;
        Shader::Optimization::SharedMemoryOrderPass(kernel.program);
        CHECK(Barriers(block) == 0);
    }
}

TEST_CASE("Shared memory order adds no barrier only some threads reach",
          "[video_core][shared-memory-order]") {
    Kernel kernel;
    SECTION("store and load under one condition") {
        kernel.Condition();
        kernel.Node(Type::If);
        kernel.Store();
        kernel.Load();
        kernel.Node(Type::EndIf);
        kernel.Block();
    }
    SECTION("inside a loop") {
        kernel.Block();
        kernel.Block();
        kernel.Node(Type::Loop);
        kernel.Store();
        kernel.Load();
        kernel.Block();
        kernel.Node(Type::Repeat);
        kernel.Block();
    }
    SECTION("after a conditional exit") {
        kernel.Store();
        kernel.Node(Type::If);
        kernel.Block();
        kernel.Node(Type::Return);
        kernel.Node(Type::EndIf);
        kernel.Load();
    }
    Shader::Optimization::SharedMemoryOrderPass(kernel.program);
    for (const auto& block : kernel.blocks) {
        CHECK(Barriers(*block) == 0);
    }
}

TEST_CASE("Shared memory order puts the barrier of a loop before its header",
          "[video_core][shared-memory-order]") {
    Kernel kernel;
    IR::Block& store{kernel.Store()};
    IR::Block& header{kernel.Block()};
    kernel.Node(Type::Loop);
    IR::Block& body{kernel.Load()};
    kernel.Block();
    kernel.Node(Type::Repeat);
    kernel.Block();

    Shader::Optimization::SharedMemoryOrderPass(kernel.program);
    REQUIRE(Barriers(store) == 1);
    CHECK(store.back().GetOpcode() == IR::Opcode::Barrier);
    CHECK(Barriers(header) == 0);
    CHECK(Barriers(body) == 0);
}
