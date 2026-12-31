// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/breadth_first_search.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "video_core/nvn/shader/nvn_handle_program.h"
#include "video_core/shader_handle_program.h"

namespace {
namespace IR = Shader::IR;
using IR::Opcode;
using IR::Value;

class HandleEnvironment final : public Shader::Environment {
public:
    bool integer_texture{};
    bool nvn_hle{};
    u32 format_reads{};
    u32 expected_handle{0xabc};
    std::map<std::pair<u32, u32>, u32> cbuf_values{{{0, 0}, 0xabc}};

    u64 ReadInstruction(u32) override { throw std::logic_error("Unexpected instruction read"); }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        const auto it = cbuf_values.find({index, offset});
        REQUIRE(it != cbuf_values.end());
        return it->second;
    }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32 handle) override {
        REQUIRE(handle == expected_handle);
        ++format_reads;
        return integer_texture;
    }
    bool IsNvnHleProgram() const override { return nvn_hle; }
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

struct HandleProgram {
    Shader::ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::Block left{pool};
    IR::Block right{pool};
    IR::Block merge{pool};
    IR::Block* insertion_block{&block};
    IR::Program program;
    HandleEnvironment env;
    bool handle_table_arrays{true};
    u32 sampled_image_limit{};

    HandleProgram() {
        program.stage = Shader::Stage::Fragment;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
    }

    Value Emit(Opcode opcode, std::initializer_list<Value> args = {}) {
        insertion_block->AppendNewInst(opcode, args);
        return Value{&insertion_block->back()};
    }

    Value Storage(u32 offset) {
        return Emit(Opcode::LoadStorage32, {Value{0U}, Value{offset}});
    }

    Value Add(Value lhs, Value rhs) {
        return Emit(Opcode::IAdd32, {lhs, rhs});
    }

    Value Phi(Value first, Value second) {
        block.AddBranch(&left);
        block.AddBranch(&right);
        left.AddBranch(&merge);
        right.AddBranch(&merge);
        program.blocks = {&block, &left, &right, &merge};
        program.post_order_blocks = {&merge, &right, &left, &block};
        insertion_block = &merge;
        const Value value{Emit(Opcode::Phi)};
        value.Inst()->SetFlags(IR::Type::U32);
        value.Inst()->AddPhiOperand(&left, first);
        value.Inst()->AddPhiOperand(&right, second);
        return value;
    }

    IR::Inst& Sample(Value handle, Shader::TextureType type = Shader::TextureType::Color2D) {
        IR::IREmitter ir{*insertion_block};
        IR::TextureInstInfo flags{};
        flags.type.Assign(type);
        return *ir.ImageSampleExplicitLod(handle,
                                         ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f)),
                                         ir.Imm32(0.0f), {}, flags).Inst();
    }

    void Run() {
        Shader::HostTranslateInfo host;
        host.support_handle_table_arrays = handle_table_arrays;
        host.max_per_stage_descriptor_sampled_images = sampled_image_limit;
        host.ApplyDescriptorLimitPolicy();
        Shader::Optimization::TexturePass(env, program, host);
    }

    const Shader::TextureDescriptor& Descriptor(const IR::Inst& sample) const {
        REQUIRE(sample.GetOpcode() == Opcode::ImageSampleExplicitLod);
        const u32 index{sample.Flags<IR::TextureInstInfo>().descriptor_index};
        REQUIRE(index < program.info.texture_descriptors.size());
        return program.info.texture_descriptors[index];
    }

    u32 Evaluate(const IR::Inst& sample, u32 first = 0x1234, u32 second = 0x50) const {
        const u32 index{Descriptor(sample).handle_program};
        REQUIRE(index < program.info.handle_programs.size());
        const auto result{Shader::EvaluateHandleProgram(
            program.info.handle_programs[index],
            [](u32, u32) -> u32 { throw std::logic_error("Unexpected evaluator cbuf read"); },
            [=](u32 binding, u32 offset) {
                REQUIRE(binding == 0);
                REQUIRE((offset == 0 || offset == 4));
                return offset == 0 ? first : second;
            })};
        REQUIRE(result.has_value());
        return *result;
    }
};

struct HandleTestMemory {
    std::map<GPUVAddr, u32> words;
    template <typename T>
    T Read(GPUVAddr address) const {
        const auto word = [&](GPUVAddr at) -> u64 {
            const auto it = words.find(at);
            return it != words.end() ? it->second : 0U;
        };
        if constexpr (sizeof(T) == 8) {
            return static_cast<T>(word(address) | (word(address + 4) << 32));
        } else {
            return static_cast<T>(word(address));
        }
    }
};

struct SnapshotMemory {
    std::array<u8, 0x4000> bytes{};

    template <typename T>
    T Read(GPUVAddr address) const {
        T value{};
        std::memcpy(&value, bytes.data() + address, sizeof(value));
        return value;
    }

    const u8* GetPointer(GPUVAddr address) const {
        return bytes.data() + address;
    }
};

struct LightTable {
    Value light;
    Value handle;

    explicit LightTable(HandleProgram& shader) {
        const Value list_offset{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
        light = shader.Emit(Opcode::LoadStorage32, {Value{0U}, list_offset});
        const Value entry{shader.Emit(Opcode::IMul32, {light, Value{96U}})};
        const Value handle_offset{shader.Add(entry, Value{16U})};
        handle = shader.Emit(Opcode::LoadStorage32, {Value{1U}, handle_offset});
    }
};

u32 EvaluateTableElement(const HandleProgram& shader, const Shader::TextureDescriptor& descriptor,
                         u32 element) {
    REQUIRE(descriptor.handle_program < shader.program.info.handle_programs.size());
    const auto result{Shader::EvaluateHandleProgram(
        shader.program.info.handle_programs[descriptor.handle_program],
        [](u32, u32) -> u32 { throw std::logic_error("Unexpected evaluator cbuf read"); },
        [](u32 binding, u32 offset) -> u32 {
            REQUIRE(binding == 1);
            return 0x1000 + offset;
        },
        element)};
    REQUIRE(result.has_value());
    return *result;
}
}

TEST_CASE("NVN graphics keeps a guarded per-primitive texture word in the shader",
          "[video_core][texture_handles][guarded-sample]") {
    enum class Form { Selected, Reversed, Merged, Global, Combined };
    const Form form = GENERATE(Form::Selected, Form::Reversed, Form::Merged, Form::Global,
                               Form::Combined);
    HandleProgram shader;
    shader.env.nvn_hle = true;
    shader.env.cbuf_values[{0, 0x518}] = 0xABC;
    shader.env.cbuf_values[{2, 0x568}] = 0x20300000;
    shader.env.expected_handle = form == Form::Combined ? 0xABCU : 0x20300ABCU;
    const Value attr{
        shader.Emit(Opcode::GetAttribute, {Value{IR::Attribute::Generic2X}, Value{0U}})};
    const Value instance{shader.Emit(Opcode::BitCastU32F32, {attr})};
    const Value base{shader.Emit(Opcode::IMul32, {instance, Value{352U}})};
    const Value offset{shader.Add(base, Value{4U})};
    const Value limit{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0x518U}})};
    const Value inside{shader.Emit(Opcode::ULessThanEqual, {shader.Add(offset, Value{4U}), limit})};
    Value loaded;
    if (form == Form::Global) {
        const Value pair{shader.Emit(Opcode::CompositeConstructU32x2, {offset, Value{1U}})};
        loaded = shader.Emit(Opcode::LoadGlobal32, {shader.Emit(Opcode::PackUint2x32, {pair})});
    } else {
        loaded = shader.Emit(Opcode::LoadStorage32, {Value{0U}, offset});
    }
    Value selected;
    if (form == Form::Merged) {
        const Value old{shader.Emit(Opcode::SelectU32, {inside, offset, Value{0U}})};
        selected = shader.Phi(old, loaded);
    } else if (form == Form::Reversed) {
        const Value outside{shader.Emit(Opcode::LogicalNot, {inside})};
        selected = shader.Emit(Opcode::SelectU32, {outside, Value{0U}, loaded});
    } else {
        selected = shader.Emit(Opcode::SelectU32, {inside, loaded, Value{0U}});
    }
    Value handle{selected};
    if (form != Form::Combined) {
        const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x568U}})};
        handle = form == Form::Reversed ? shader.Emit(Opcode::BitwiseOr32, {sampler, selected})
                                        : shader.Emit(Opcode::BitwiseOr32, {selected, sampler});
    }
    auto& sample = shader.Sample(handle);
    Shader::HostTranslateInfo host;
    host.nvn_bindless_table = true;
    Shader::Optimization::TexturePass(shader.env, shader.program, host);

    REQUIRE(shader.Descriptor(sample).bindless);
    CHECK(shader.env.format_reads == 0);
    CHECK(shader.program.info.handle_programs.empty());
    const auto uses = [&](const Value& value) {
        const auto match = [&](const IR::Inst* inst) -> std::optional<bool> {
            return inst == value.InstRecursive() ? std::optional{true} : std::nullopt;
        };
        return IR::BreadthFirstSearch(sample.Arg(0), match).has_value();
    };
    CHECK(uses(handle));
    CHECK(uses(loaded));
    CHECK(uses(inside));
    CHECK(uses(instance));
}

TEST_CASE("NVN graphics keeps the texture when tracking finds only a separate sampler",
          "[video_core][texture_handles][sampler-only]") {
    enum class Form { Varying, Reversed, Joined, UniformPair, TextureOnly, NonNvn };
    const Form form = GENERATE(Form::Varying, Form::Reversed, Form::Joined, Form::UniformPair,
                               Form::TextureOnly, Form::NonNvn);
    HandleProgram shader;
    shader.env.nvn_hle = form != Form::NonNvn;
    shader.env.cbuf_values[{2, 0x168}] = 0x123;
    shader.env.cbuf_values[{2, 0x568}] = 0x20300000;
    const Value instance{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
    const Value offset{shader.Emit(Opcode::IMul32, {instance, Value{32U}})};
    const Value loaded{shader.Emit(Opcode::LoadStorage32, {Value{0U}, offset})};
    const Value uniform{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x168U}})};
    const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x568U}})};
    const Value texture{form == Form::UniformPair ? uniform : loaded};
    Value handle{form == Form::Reversed ? shader.Emit(Opcode::BitwiseOr32, {sampler, texture})
                                        : shader.Emit(Opcode::BitwiseOr32, {texture, sampler})};
    if (form == Form::Joined) {
        handle = shader.Phi(loaded, handle);
    } else if (form == Form::TextureOnly) {
        handle = uniform;
    }
    shader.env.expected_handle = form == Form::UniformPair ? 0x20300123U
                                 : form == Form::TextureOnly ? 0x123U
                                                            : 0x20300000U;
    auto& sample = shader.Sample(handle);
    Shader::HostTranslateInfo host;
    host.nvn_bindless_table = true;
    Shader::Optimization::TexturePass(shader.env, shader.program, host);

    const auto& desc = shader.Descriptor(sample);
    if (form == Form::UniformPair || form == Form::TextureOnly || form == Form::NonNvn) {
        CHECK_FALSE(desc.bindless);
        CHECK(desc.has_secondary == (form == Form::UniformPair));
        CHECK(shader.env.format_reads == 1);
        return;
    }
    REQUIRE(desc.bindless);
    CHECK(shader.env.format_reads == 0);
    CHECK(shader.program.info.handle_programs.empty());
    for (const auto& value : {loaded, sampler, handle}) {
        const auto match = [&](const IR::Inst* inst) -> std::optional<bool> {
            return inst == value.InstRecursive() ? std::optional{true} : std::nullopt;
        };
        CHECK(IR::BreadthFirstSearch(sample.Arg(0), match).has_value());
    }
}

TEST_CASE("NVN texture handles can follow a draw-uniform global pointer",
          "[video_core][texture_handles][nvn]") {
    HandleProgram shader;
    shader.env.nvn_hle = true;
    const Value low{shader.Emit(Opcode::GetCbufU32, {Value{3U}, Value{8U}})};
    const Value high{shader.Emit(Opcode::GetCbufU32, {Value{3U}, Value{12U}})};
    const Value pair{shader.Emit(Opcode::CompositeConstructU32x2, {low, high})};
    const Value ptr{shader.Emit(Opcode::PackUint2x32, {pair})};
    const Value addr{shader.Emit(Opcode::IAdd64, {ptr, Value{u64{16}}})};
    const Value load{shader.Emit(Opcode::LoadGlobal32, {addr})};
    const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x568U}})};
    const u32 variant = GENERATE(0U, 1U, 2U, 3U, 4U);
    const bool separate = variant != 0;
    Value texture{load};
    if (variant == 4) {
        const Value depth{shader.Emit(Opcode::BitCastF32U32,
                                      {shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})})};
        const Value inside{shader.Emit(Opcode::FPOrdGreaterThan32, {depth, Value{1.0f}})};
        const Value other{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R1}})};
        texture = shader.Emit(Opcode::SelectU32, {inside, load, other});
        shader.Emit(Opcode::ConditionRef, {inside});
        shader.block.AddBranch(&shader.left);
        shader.block.AddBranch(&shader.merge);
        shader.left.AddBranch(&shader.merge);
        shader.program.blocks = {&shader.block, &shader.left, &shader.merge};
        shader.program.post_order_blocks = {&shader.merge, &shader.left, &shader.block};
        shader.insertion_block = &shader.left;
    } else if (variant >= 2) {
        texture = shader.Emit(Opcode::ShuffleIndex, {load, Value{0U}, Value{31U}, Value{0U}});
    }
    if (separate) {
        texture = variant == 3 ? shader.Emit(Opcode::BitwiseOr32, {sampler, texture})
                               : shader.Emit(Opcode::BitwiseOr32, {texture, sampler});
    }
    auto& sample{shader.Sample(texture)};
    shader.Run();

    const auto index = shader.Descriptor(sample).handle_program;
    REQUIRE(index < shader.program.info.handle_programs.size());
    const auto& code = shader.program.info.handle_programs[index];
    const auto uniform = [](u32 bank, u32 offset) {
        if (bank == 2) {
            CHECK(offset == 0x568);
            return VideoCommon::Nvn::GuestSamplerWord(0x28300000U, 0x80U);
        }
        CHECK(bank == 3);
        return offset == 8 ? 0xfffffff8U : 2U;
    };
    const auto storage = [](u32) { return VideoCommon::Nvn::HandleProgramBuffer{}; };
    const auto read = [](u64 address) -> std::optional<u32> {
        CHECK(address == 0x300000008ULL);
        return 0x54321U;
    };
    CHECK(VideoCommon::Nvn::EvaluateHandleProgram(code, 16, uniform, storage, read) ==
          (separate ? 0x20354321U : 0x54321U));
    CHECK(VideoCommon::Nvn::GuestSamplerWord(0, 42) == 0);
    CHECK(VideoCommon::Nvn::GuestSamplerWord(0x01000000, 17) == 0);
    CHECK_FALSE(VideoCommon::Nvn::EvaluateHandleProgram(
        code, 16, uniform, storage, [](u64) -> std::optional<u32> { return std::nullopt; }));
}

TEST_CASE("A nested handle use can exclude the edge bypassing its global load",
          "[video_core][texture_handles][guarded-global]") {
    enum class Guard { Same, Reversed, Conjoined, Rejoined, Negated, Unrelated, Joined, NonNvn };
    const Guard form = GENERATE(Guard::Same, Guard::Reversed, Guard::Conjoined, Guard::Negated,
                                Guard::Unrelated, Guard::Joined, Guard::NonNvn, Guard::Rejoined);
    HandleProgram shader;
    shader.env.nvn_hle = form != Guard::NonNvn;
    IR::Block test{shader.pool};
    IR::Block lane{shader.pool};
    IR::Block use{shader.pool};
    IR::Block done{shader.pool};
    const Value stale{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
    const Value a{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
    const Value b{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R1}})};
    const Value enabled{shader.Emit(Opcode::INotEqual, {a, Value{0U}})};
    const Value active{shader.Emit(Opcode::IEqual, {b, Value{0U}})};
    shader.Emit(Opcode::ConditionRef, {enabled});
    shader.block.AddBranch(&shader.left);
    shader.block.AddBranch(&shader.merge);
    shader.insertion_block = &shader.left;
    const Value pair{shader.Emit(Opcode::GetCbufU32x2, {Value{3U}, Value{8U}})};
    const Value ptr{shader.Emit(Opcode::PackUint2x32, {pair})};
    const Value loaded{shader.Emit(Opcode::LoadGlobal32, {ptr})};
    shader.left.AddBranch(&shader.right);
    shader.right.AddBranch(&shader.merge);
    shader.insertion_block = &shader.merge;
    const Value handle{shader.Emit(Opcode::Phi)};
    handle.Inst()->SetFlags(IR::Type::U32);
    if (form == Guard::Reversed) {
        handle.Inst()->AddPhiOperand(&shader.right, loaded);
        handle.Inst()->AddPhiOperand(&shader.block, stale);
    } else {
        handle.Inst()->AddPhiOperand(&shader.block, stale);
        handle.Inst()->AddPhiOperand(&shader.right, loaded);
    }
    IR::Block side{shader.pool};
    IR::Block resume{shader.pool};
    if (form == Guard::Rejoined) {
        shader.Emit(Opcode::ConditionRef, {active});
        shader.merge.AddBranch(&side);
        side.AddBranch(&resume);
        resume.AddBranch(&test);
    }
    shader.merge.AddBranch(&test);
    shader.insertion_block = &test;
    Value guard{enabled};
    if (form == Guard::Conjoined) {
        guard = shader.Emit(Opcode::LogicalAnd, {active, enabled});
    } else if (form == Guard::Negated) {
        guard = shader.Emit(Opcode::LogicalNot, {enabled});
    } else if (form == Guard::Unrelated) {
        guard = active;
    }
    shader.Emit(Opcode::ConditionRef, {guard});
    test.AddBranch(&lane);
    test.AddBranch(form == Guard::Joined ? &use : &done);
    shader.insertion_block = &lane;
    shader.Emit(Opcode::ConditionRef, {active});
    lane.AddBranch(&use);
    lane.AddBranch(&done);
    use.AddBranch(&done);
    shader.insertion_block = &use;
    shader.program.blocks = {&shader.block, &shader.left, &shader.right, &shader.merge,
                             &test, &lane, &use, &done};
    shader.program.post_order_blocks = {&done, &use, &lane, &test, &shader.merge, &shader.right,
                                        &shader.left, &shader.block};
    if (form == Guard::Rejoined) {
        auto& blocks = shader.program.blocks;
        blocks.insert(blocks.begin() + 4, {&side, &resume});
        auto& order = shader.program.post_order_blocks;
        order.insert(order.begin() + 4, {&resume, &side});
    }
    auto& sample{shader.Sample(handle)};
    shader.Run();
    const auto index = shader.Descriptor(sample).handle_program;
    if (form != Guard::Same && form != Guard::Reversed && form != Guard::Conjoined &&
        form != Guard::Rejoined) {
        CHECK(index == ~0U);
        return;
    }
    REQUIRE(index < shader.program.info.handle_programs.size());
    const auto uniform = [](u32 bank, u32 offset) {
        CHECK(bank == 3);
        return offset == 8 ? 0x38U : 2U;
    };
    const auto storage = [](u32) { return VideoCommon::Nvn::HandleProgramBuffer{}; };
    const auto read = [](u64 address) -> std::optional<u32> {
        CHECK(address == 0x200000038ULL);
        return 0x824eU;
    };
    CHECK(VideoCommon::Nvn::EvaluateHandleProgram(shader.program.info.handle_programs[index], 16,
                                                  uniform, storage, read) == 0x824eU);
}

TEST_CASE("NVN texture addresses scale a uniform index through a packed left shift",
          "[video_core][texture_handles][nvn]") {
    enum class Form { Clamped, Literal, NonzeroLow, LowResult, LaneIndex, LaneShift, Wide, Dynamic };
    const Form form = GENERATE(Form::Clamped, Form::Literal, Form::NonzeroLow, Form::LowResult,
                               Form::LaneIndex, Form::LaneShift, Form::Wide, Form::Dynamic);
    HandleProgram shader;
    shader.env.nvn_hle = true;
    const Value root{shader.Emit(Opcode::GetCbufU32x2, {Value{17U}, Value{1792U}})};
    const Value low{shader.Emit(Opcode::CompositeExtractU32x2, {root, Value{0U}})};
    const Value high{shader.Emit(Opcode::CompositeExtractU32x2, {root, Value{1U}})};
    const Value lane{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
    const Value offset{form == Form::Dynamic ? lane : Value{64U}};
    const Value index{shader.Emit(Opcode::GetCbufU32, {Value{7U}, offset})};
    const Value lower{form == Form::NonzeroLow ? 0x80000000U : 0U};
    const Value upper{form == Form::LaneIndex ? lane : index};
    const Value pair{shader.Emit(Opcode::CompositeConstructU32x2, {lower, upper})};
    const Value packed{shader.Emit(Opcode::PackUint2x32, {pair})};
    const Value distance{form == Form::Wide ? 32U : 3U};
    const Value clamp{shader.Emit(Opcode::UMin32,
                                  {form == Form::LaneShift ? lane : distance, Value{32U}})};
    const Value shift{shader.Emit(Opcode::ShiftLeftLogical64,
                                  {packed, form == Form::Literal ? distance : clamp})};
    const Value split{shader.Emit(Opcode::UnpackUint2x32, {shift})};
    const Value component{form == Form::LowResult ? 0U : 1U};
    const Value scaled{shader.Emit(Opcode::CompositeExtractU32x2, {split, component})};
    const Value sum{shader.Add(low, scaled)};
    const Value carry{shader.Emit(Opcode::GetCarryFromOp, {sum})};
    const Value delta{shader.Emit(Opcode::SelectU32, {carry, Value{1U}, Value{0U}})};
    const Value words{shader.Emit(Opcode::CompositeConstructU32x2, {sum, shader.Add(high, delta)})};
    const Value address{shader.Emit(Opcode::PackUint2x32, {words})};
    const Value texture{shader.Emit(Opcode::LoadGlobal32, {address})};
    const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x568U}})};
    auto& sample = shader.Sample(shader.Emit(Opcode::BitwiseOr32, {texture, sampler}));
    Shader::HostTranslateInfo host;
    host.nvn_bindless_table = true;
    Shader::Optimization::TexturePass(shader.env, shader.program, host);

    const auto& descriptor = shader.Descriptor(sample);
    if (form != Form::Clamped && form != Form::Literal) {
        CHECK(descriptor.bindless);
        CHECK(shader.program.info.handle_programs.empty());
        return;
    }
    CHECK_FALSE(descriptor.bindless);
    REQUIRE(descriptor.handle_program < shader.program.info.handle_programs.size());
    const auto& code = shader.program.info.handle_programs[descriptor.handle_program];
    for (const u32 value : {0U, 5U, 0xe0000003U, 0x1fffffffU}) {
        const auto uniform = [value](u32 bank, u32 at) {
            if (bank == 17) {
                REQUIRE((at == 1792 || at == 1796));
                return at == 1792 ? 0xfffffff8U : 2U;
            }
            if (bank == 7) {
                REQUIRE(at == 64);
                return value;
            }
            REQUIRE(bank == 2);
            REQUIRE(at == 0x568);
            return 0x20300000U;
        };
        const auto storage = [](u32) { return VideoCommon::Nvn::HandleProgramBuffer{}; };
        const auto read = [value](u64 at) -> std::optional<u32> {
            CHECK(at == 0x2fffffff8ULL + (value << 3));
            return 0x54321U;
        };
        CHECK(VideoCommon::Nvn::EvaluateHandleProgram(code, 16, uniform, storage, read) ==
              0x20354321U);
    }
}

TEST_CASE("Computed texture handles find the highest set bit of a draw-uniform word",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const Value bit{shader.Emit(Opcode::FindUMsb32, {shader.Storage(0)})};
    auto& sample{shader.Sample(shader.Add(shader.Storage(4), bit))};
    shader.Run();

    CHECK(shader.Evaluate(sample, 0U, 8U) == 7U);
    CHECK(shader.Evaluate(sample, 1U, 8U) == 8U);
    CHECK(shader.Evaluate(sample, 0x124U, 8U) == 16U);
    CHECK(shader.Evaluate(sample, 0x80000000U, 8U) == 39U);
}

TEST_CASE("Sampled descriptors distinguish static and computed handles",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    auto& first{shader.Sample(shader.Storage(0))};
    auto& second{shader.Sample(shader.Storage(4))};
    auto& repeated{shader.Sample(shader.Storage(0))};
    auto& fixed{shader.Sample(shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}}))};
    shader.Run();

    CHECK(shader.program.info.handle_programs.size() == 2);
    CHECK(shader.program.info.texture_descriptors.size() == 3);
    CHECK(shader.Descriptor(first).handle_program != shader.Descriptor(second).handle_program);
    CHECK(shader.Descriptor(first).handle_program == shader.Descriptor(repeated).handle_program);
    CHECK(shader.Descriptor(fixed).handle_program == ~0U);
    CHECK(first.Flags<IR::TextureInstInfo>().descriptor_index ==
          repeated.Flags<IR::TextureInstInfo>().descriptor_index);
    CHECK(first.Flags<IR::TextureInstInfo>().descriptor_index !=
          fixed.Flags<IR::TextureInstInfo>().descriptor_index);
    CHECK(shader.Evaluate(first) == 0x1234);
    CHECK(shader.Evaluate(second) == 0x50);
    CHECK(shader.Evaluate(repeated, 0x5678) == 0x5678);
}

TEST_CASE("Computed handles do not share the static texture format cache",
          "[video_core][texture_handles]") {
    for (const bool dynamic_first : {false, true}) {
        CAPTURE(dynamic_first);
        HandleProgram shader;
        shader.env.integer_texture = true;
        const Value dynamic{shader.Storage(0)};
        const Value fixed{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
        auto& first{shader.Sample(dynamic_first ? dynamic : fixed)};
        auto& second{shader.Sample(dynamic_first ? fixed : dynamic)};
        auto& third{shader.Sample(fixed)};
        shader.Run();

        const auto& static_sample{dynamic_first ? second : first};
        const auto& dynamic_sample{dynamic_first ? first : second};
        CHECK(shader.program.info.texture_descriptors.size() == 2);
        CHECK(static_sample.Flags<IR::TextureInstInfo>().is_integer == 1);
        CHECK(third.Flags<IR::TextureInstInfo>().is_integer == 1);
        CHECK(dynamic_sample.Flags<IR::TextureInstInfo>().is_integer == 0);
        CHECK(shader.Descriptor(static_sample).is_integer);
        CHECK_FALSE(shader.Descriptor(dynamic_sample).is_integer);
        CHECK(shader.env.format_reads == 1);
    }
}

TEST_CASE("A sampled handle keeps a storage-indexed cbuf texture with its sampler",
          "[video_core][texture_handles]") {
    for (const bool sampler_first : {false, true}) {
        HandleProgram shader;
        shader.env.cbuf_values = {{{6, 0}, 0x123}, {{2, 0x570}, 0x24000000}};
        shader.env.expected_handle = 0x24000123;
        const Value offset{shader.Emit(Opcode::ShiftLeftLogical32, {shader.Storage(0), Value{4U}})};
        const Value texture{shader.Emit(Opcode::GetCbufU32, {Value{6U}, offset})};
        const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x570U}})};
        auto& sample{shader.Sample(shader.Emit(Opcode::BitwiseOr32,
                                              {sampler_first ? sampler : texture,
                                               sampler_first ? texture : sampler}))};
        shader.Run();
        const auto& descriptor = shader.Descriptor(sample);
        CHECK(descriptor.handle_program == ~0U);
        CHECK(descriptor.count > 1);
        CHECK(descriptor.size_shift == 4);
        CHECK(descriptor.cbuf_index == 6);
        CHECK(descriptor.cbuf_offset == 0);
        CHECK(descriptor.has_secondary);
        CHECK(descriptor.secondary_cbuf_index == 2);
        CHECK(descriptor.secondary_cbuf_offset == 0x570);
        CHECK(shader.program.info.handle_programs.empty());
        REQUIRE_FALSE(sample.Arg(0).IsEmpty());
        const auto* selection = sample.Arg(0).InstRecursive();
        REQUIRE(selection->GetOpcode() == Opcode::UMin32);
        const auto* index = selection->Arg(0).InstRecursive();
        REQUIRE(index->GetOpcode() == Opcode::ShiftRightLogical32);
        CHECK(index->Arg(0).Resolve() == offset.Resolve());
        CHECK(index->Arg(1).U32() == 4);
    }
}

TEST_CASE("Combining static cbuf handles keeps the static descriptor path",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const Value texture{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
    const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
    auto& sample{shader.Sample(shader.Emit(Opcode::BitwiseOr32, {texture, sampler}))};
    shader.Run();
    CHECK(shader.Descriptor(sample).handle_program == ~0U);
    CHECK(shader.Descriptor(sample).has_secondary);
    CHECK(shader.program.info.handle_programs.empty());
}

TEST_CASE("A handle that drops one word on a run-time condition keeps both words",
          "[video_core][texture_handles]") {
    for (const bool sampler_kept : {false, true}) {
        for (const bool pair_first : {false, true}) {
            CAPTURE(sampler_kept, pair_first);
            HandleProgram shader;
            shader.env.cbuf_values = {{{2, 0x248}, 0x123}, {{2, 0x5c0}, 0x24000000}};
            shader.env.expected_handle = 0x24000123;
            const auto word = [&](u32 offset) {
                return shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{offset}});
            };
            const Value condition{
                shader.Emit(Opcode::IEqual, {shader.Emit(Opcode::LaneId), Value{0U}})};
            const Value pair{shader.Emit(Opcode::BitwiseOr32, {word(0x5c0), word(0x248)})};
            const Value single{word(sampler_kept ? 0x5c0 : 0x248)};
            auto& sample{shader.Sample(
                shader.Emit(Opcode::SelectU32, {condition, pair_first ? pair : single,
                                                pair_first ? single : pair}))};
            shader.Run();
            const auto& descriptor = shader.Descriptor(sample);
            CHECK(descriptor.count == 1);
            CHECK(descriptor.cbuf_index == 2);
            CHECK(descriptor.cbuf_offset == 0x248);
            REQUIRE(descriptor.has_secondary);
            CHECK(descriptor.secondary_cbuf_index == 2);
            CHECK(descriptor.secondary_cbuf_offset == 0x5c0);
        }
    }
}

TEST_CASE("A handle selected again on every loop iteration keeps the word the loop starts from",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.env.cbuf_values = {{{2, 0x248}, 0x123}, {{2, 0x5c0}, 0x24000000}};
    shader.env.expected_handle = 0x123;
    const auto word = [&](u32 offset) {
        return shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{offset}});
    };
    const Value initial{word(0x248)};
    const Value other{word(0x5c0)};
    const Value condition{shader.Emit(Opcode::IEqual, {shader.Emit(Opcode::LaneId), Value{0U}})};
    const Value handle{shader.Phi(initial, other)};
    const Value shifted{shader.Emit(Opcode::ShiftLeftLogical32, {handle, Value{1U}})};
    const Value selected{shader.Emit(Opcode::SelectU32, {condition, shifted, other})};
    handle.Inst()->SetArg(1, selected);
    auto& sample{shader.Sample(handle)};
    shader.Run();
    const auto& descriptor = shader.Descriptor(sample);
    CHECK(descriptor.cbuf_index == 2);
    CHECK(descriptor.cbuf_offset == 0x248);
    CHECK_FALSE(descriptor.has_secondary);
}

TEST_CASE("A handle built from its own previous value ends the search",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.env.cbuf_values = {{{2, 0x248}, 0x123}, {{2, 0x5c0}, 0x24000000}};
    shader.env.expected_handle = 0x123;
    const auto word = [&](u32 offset) {
        return shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{offset}});
    };
    const Value initial{word(0x248)};
    const Value other{word(0x5c0)};
    const Value handle{shader.Phi(initial, other)};
    Value next{handle};
    for (u32 i = 0; i < 24; ++i) {
        const Value low{shader.Emit(Opcode::BitwiseAnd32, {next, Value{0xfffffU}})};
        const Value high{shader.Emit(Opcode::BitwiseAnd32, {next, Value{0xfff00000U}})};
        next = shader.Emit(Opcode::BitwiseOr32, {low, high});
    }
    handle.Inst()->SetArg(1, shader.Emit(Opcode::BitwiseOr32, {next, other}));
    auto& sample{shader.Sample(handle)};
    shader.Run();
    const auto& descriptor = shader.Descriptor(sample);
    CHECK(descriptor.cbuf_index == 2);
}

TEST_CASE("Failed Phi handle subtrees discard their cached values",
          "[video_core][texture_handles]") {
    for (const bool nested : {false, true}) {
        for (const bool retained_slot : {false, true}) {
            CAPTURE(nested, retained_slot);
            HandleProgram shader;
            const Value shared{shader.Storage(0)};
            const Value retained{shader.Storage(4)};
            const Value unsupported{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
            const Value subtree{nested ? shader.Add(shared, retained) : shared};
            const Value failed{shader.Add(subtree, unsupported)};
            Value fallback{shader.Add(subtree, Value{7U})};
            if (retained_slot) {
                fallback = shader.Add(fallback, retained);
            }
            Value handle{shader.Phi(failed, fallback)};
            if (retained_slot) {
                handle = shader.Add(retained, handle);
            }
            auto& sample{shader.Sample(handle)};
            shader.Run();

            REQUIRE(shader.program.info.handle_programs.size() == 1);
            CHECK(shader.Evaluate(sample) ==
                  0x1234U + 7U + (nested ? 0x50U : 0U) + (retained_slot ? 2U * 0x50U : 0U));
            CHECK(shader.Evaluate(sample, 0x5678, 0x90) ==
                  0x5678U + 7U + (nested ? 0x90U : 0U) + (retained_slot ? 2U * 0x90U : 0U));
        }
    }
}

TEST_CASE("Handle tables are read for every element at once", "[video_core][texture_handles]") {
    constexpr GPUVAddr cbuf = 0x1000;
    HandleTestMemory memory;
    memory.words[cbuf + 0x10] = 0x2000;
    memory.words[cbuf + 0x14] = 0;
    memory.words[cbuf + 0x20] = 0x60;
    for (u32 element = 0; element < 4; ++element) {
        memory.words[0x2000 + 0x10 + element * 0x60] = 0x100 + element;
    }
    Shader::Info info;
    info.storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 0x10, .count = 1, .is_written = false});
    using Op = Shader::HandleOp;
    info.handle_programs.push_back({static_cast<u32>(Op::Index), static_cast<u32>(Op::Cbuf), 0U,
                                    0x20U, static_cast<u32>(Op::Mul),
                                    static_cast<u32>(Op::Immediate), 0x10U,
                                    static_cast<u32>(Op::Add), static_cast<u32>(Op::Storage), 0U});
    u32 cbuf_reads{};
    const auto cbuf_address = [&cbuf_reads](u32 index) -> GPUVAddr {
        ++cbuf_reads;
        return index == 0 ? cbuf : 0;
    };
    std::vector<u32> handles;
    VideoCommon::EvaluateTextureHandles(info, 0, memory, cbuf_address, 0, 4,
                                        [&handles](u32 element, u32 handle) {
                                            CHECK(element == handles.size());
                                            handles.push_back(handle);
                                        });
    CHECK(handles == std::vector<u32>{0x100, 0x101, 0x102, 0x103});
    CHECK(cbuf_reads == 2);
    for (u32 element = 0; element < 4; ++element) {
        CHECK(VideoCommon::EvaluateTextureHandle(info, 0, memory, cbuf_address, 0, element) ==
              0x100 + element);
    }
}

TEST_CASE("Handle program snapshots validate their cbuf and memory reads",
          "[video_core][texture_handles]") {
    constexpr GPUVAddr cbuf = 0x100;
    SnapshotMemory memory;
    const u64 storage_base = 0x1800;
    std::memcpy(memory.bytes.data() + cbuf + 0x10, &storage_base, sizeof(storage_base));
    const u32 stride = 0x60;
    std::memcpy(memory.bytes.data() + cbuf + 0x20, &stride, sizeof(stride));
    const u32 handle0 = 0x1234;
    const u32 handle1 = 0x5678;
    std::memcpy(memory.bytes.data() + storage_base + 0x10, &handle0, sizeof(handle0));
    std::memcpy(memory.bytes.data() + storage_base + 0x10 + stride, &handle1, sizeof(handle1));
    Shader::Info info;
    info.storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 0x10, .count = 1, .is_written = false});
    using Op = Shader::HandleOp;
    info.handle_programs.push_back({static_cast<u32>(Op::Index), static_cast<u32>(Op::Cbuf), 0U,
                                    0x20U, static_cast<u32>(Op::Mul),
                                    static_cast<u32>(Op::Immediate), 0x10U,
                                    static_cast<u32>(Op::Add), static_cast<u32>(Op::Storage), 0U});
    const auto cbuf_address = [&](u32 index) -> GPUVAddr { return index == 0 ? cbuf : 0; };
    const auto snapshot = VideoCommon::RecordHandleProgram(info, 0, memory, cbuf_address, 0, 1);
    REQUIRE(snapshot.valid);
    CHECK(snapshot.value == handle1);
    CHECK_FALSE(snapshot.cbufs.empty());
    REQUIRE_FALSE(snapshot.memory.empty());
    for (const auto& dependency : snapshot.memory) {
        CHECK(dependency.pointer != nullptr);
    }
    CHECK(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, cbuf_address));
    CHECK_FALSE(VideoCommon::HandleProgramSnapshotMatches(
        VideoCommon::HandleProgramSnapshot{}, memory, cbuf_address));

    const u32 changed_handle = 0x9999;
    std::memcpy(memory.bytes.data() + storage_base + 0x10 + stride, &changed_handle,
                sizeof(changed_handle));
    CHECK_FALSE(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, cbuf_address));
    const u32 restored_handle = handle1;
    std::memcpy(memory.bytes.data() + storage_base + 0x10 + stride, &restored_handle,
                sizeof(restored_handle));
    CHECK(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, cbuf_address));

    const u32 changed_stride = 0x30;
    std::memcpy(memory.bytes.data() + cbuf + 0x20, &changed_stride, sizeof(changed_stride));
    CHECK_FALSE(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, cbuf_address));
    const u32 restored_stride = stride;
    std::memcpy(memory.bytes.data() + cbuf + 0x20, &restored_stride, sizeof(restored_stride));
    CHECK(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, cbuf_address));

    const auto shifted_cbuf = [](u32 index) -> GPUVAddr { return index == 0 ? 0x200 : 0; };
    CHECK_FALSE(VideoCommon::HandleProgramSnapshotMatches(snapshot, memory, shifted_cbuf));
}

TEST_CASE("Handle tables read storage buffers past binding 31 from their own base",
          "[video_core][texture_handles]") {
    constexpr GPUVAddr cbuf = 0x1000;
    HandleTestMemory memory;
    Shader::Info info;
    for (u32 binding = 0; binding < 34; ++binding) {
        info.storage_buffers_descriptors.push_back(
            {.cbuf_index = 0, .cbuf_offset = 0x10 * binding, .count = 1, .is_written = false});
        memory.words[cbuf + 0x10 * binding] = 0x10000 + 0x100 * binding;
        memory.words[cbuf + 0x10 * binding + 4] = 0;
        memory.words[0x10000 + 0x100 * binding] = binding;
    }
    using Op = Shader::HandleOp;
    info.handle_programs.push_back({static_cast<u32>(Op::Immediate), 0U,
                                    static_cast<u32>(Op::Storage), 1U,
                                    static_cast<u32>(Op::Immediate), 0U,
                                    static_cast<u32>(Op::Storage), 33U, static_cast<u32>(Op::Add)});
    const auto cbuf_address = [](u32 index) -> GPUVAddr { return index == 0 ? cbuf : 0; };
    std::vector<u32> handles;
    VideoCommon::EvaluateTextureHandles(info, 0, memory, cbuf_address, 0, 2,
                                        [&handles](u32, u32 handle) { handles.push_back(handle); });
    CHECK(handles == std::vector<u32>{34, 34});
    CHECK(VideoCommon::EvaluateTextureHandle(info, 0, memory, cbuf_address, 0) == 34U);
}

TEST_CASE("A handle read from a table at a per-invocation index is a descriptor array",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const LightTable table{shader};
    auto& first{shader.Sample(table.handle)};
    auto& second{shader.Sample(table.handle)};
    shader.Run();

    REQUIRE(shader.program.info.texture_descriptors.size() == 1);
    const auto& descriptor{shader.Descriptor(first)};
    CHECK(descriptor.count == 64);
    CHECK(descriptor.size_shift == 0);
    for (const u32 element : {0U, 1U, 63U}) {
        CHECK(EvaluateTableElement(shader, descriptor, element) == 0x1000 + element * 96 + 16);
    }
    for (const IR::Inst* const sample : {&first, &second}) {
        REQUIRE_FALSE(sample->Arg(0).IsEmpty());
        const IR::Inst* const selection{sample->Arg(0).InstRecursive()};
        REQUIRE(selection->GetOpcode() == Opcode::UMin32);
        CHECK(selection->Arg(0).Resolve() == table.light.Resolve());
        CHECK(selection->Arg(1).U32() == 63);
    }
}

TEST_CASE("A table index not defined where the texture is read takes the first element",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.insertion_block = &shader.left;
    const LightTable table{shader};
    shader.insertion_block = &shader.right;
    const Value other{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R1}})};
    auto& sample{shader.Sample(shader.Phi(table.handle, other))};
    shader.Run();

    const auto& descriptor{shader.Descriptor(sample)};
    CHECK(descriptor.count == 1);
    CHECK(EvaluateTableElement(shader, descriptor, 0) == 0x1000 + 16);
    CHECK(sample.Arg(0).IsEmpty());
}

TEST_CASE("Hosts without handle table arrays keep the word the earlier search finds",
          "[video_core][texture_handles]") {
    for (const bool supported : {false, true}) {
        CAPTURE(supported);
        HandleProgram shader;
        shader.handle_table_arrays = supported;
        shader.env.cbuf_values = {{{0, 0x520}, 0xabc}};
        const Value list_offset{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
        const Value light{shader.Emit(Opcode::LoadStorage32, {Value{0U}, list_offset})};
        const Value entry{shader.Emit(Opcode::IMul32, {light, Value{96U}})};
        const Value table{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0x520U}})};
        const Value handle{
            shader.Emit(Opcode::LoadStorage32, {Value{1U}, shader.Add(entry, table)})};
        auto& sample{shader.Sample(handle)};
        shader.Run();

        const auto& descriptor{shader.Descriptor(sample)};
        CHECK(descriptor.count == (supported ? 64U : 1U));
        CHECK((descriptor.handle_program != ~0U) == supported);
        CHECK(descriptor.cbuf_offset == (supported ? 0U : 0x520U));
    }
}

TEST_CASE("A select on a branch's own condition resolves inside that branch",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const Value depth{shader.Emit(Opcode::BitCastF32U32,
                                  {shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})})};
    const Value inside{shader.Emit(Opcode::FPOrdGreaterThan32, {depth, Value{1.0f}})};
    const Value table{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0xe0U}})};
    const Value other{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R1}})};
    const Value address{shader.Emit(Opcode::SelectU32, {inside, table, other})};
    const Value opposite{shader.Emit(
        Opcode::SelectU32, {shader.Emit(Opcode::LogicalNot, {inside}), table, other})};
    const Value unrelated{shader.Emit(
        Opcode::SelectU32,
        {shader.Emit(Opcode::FPOrdGreaterThan32, {depth, Value{2.0f}}), table, other})};
    shader.Emit(Opcode::ConditionRef, {inside});
    shader.block.AddBranch(&shader.left);
    shader.block.AddBranch(&shader.merge);
    shader.left.AddBranch(&shader.merge);
    shader.program.blocks = {&shader.block, &shader.left, &shader.merge};
    shader.program.post_order_blocks = {&shader.merge, &shader.left, &shader.block};
    shader.insertion_block = &shader.left;
    const Value taken{shader.Add(address, opposite)};
    const Value kept{shader.Add(unrelated, Value{1U})};
    shader.insertion_block = &shader.merge;
    const Value after{shader.Add(address, Value{1U})};

    Shader::Optimization::ConditionalSelectPass(shader.program);
    CHECK(taken.Inst()->Arg(0) == table);
    CHECK(taken.Inst()->Arg(1) == other);
    CHECK(kept.Inst()->Arg(0) == unrelated);
    CHECK(after.Inst()->Arg(0) == address);
}

TEST_CASE("Handles selected by shader values become a small table",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const Value depth{shader.Emit(Opcode::BitCastF32U32,
                                  {shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})})};
    const Value near_split{shader.Emit(Opcode::FPOrdGreaterThan32, {depth, Value{1.0f}})};
    const Value far_split{shader.Emit(Opcode::FPOrdGreaterThan32, {depth, Value{2.0f}})};
    const auto entry = [&](u32 offset) {
        return shader.Emit(Opcode::LoadStorage32, {Value{1U}, Value{offset}});
    };
    const Value inner{shader.Emit(Opcode::SelectU32, {far_split, entry(8), entry(4)})};
    const Value handle{shader.Emit(Opcode::SelectU32, {near_split, inner, entry(0)})};

    SECTION("supported") {
        auto& sample{shader.Sample(handle)};
        shader.Run();
        const auto& descriptor{shader.Descriptor(sample)};
        REQUIRE(descriptor.count == 4);
        CHECK(EvaluateTableElement(shader, descriptor, 0) == 0x1000);
        CHECK(EvaluateTableElement(shader, descriptor, 1) == 0x1004);
        CHECK(EvaluateTableElement(shader, descriptor, 2) == 0x1000);
        CHECK(EvaluateTableElement(shader, descriptor, 3) == 0x1008);
        CHECK_FALSE(sample.Arg(0).IsImmediate());
    }
    SECTION("a table of the exact size of the descriptor budget") {
        shader.sampled_image_limit = 4;
        auto& sample{shader.Sample(handle)};
        shader.Run();
        CHECK(shader.Descriptor(sample).count == 4);
    }
    SECTION("a table larger than the descriptor budget") {
        shader.sampled_image_limit = 3;
        shader.Sample(handle);
        CHECK_THROWS_AS(shader.Run(), Shader::NotImplementedException);
    }
    SECTION("a static descriptor next to a table counts towards the budget") {
        const bool static_first{GENERATE(false, true)};
        const u32 limit{GENERATE(4U, 5U)};
        CAPTURE(static_first, limit);
        const Value fixed{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
        shader.sampled_image_limit = limit;
        auto& first{shader.Sample(static_first ? fixed : handle)};
        auto& second{shader.Sample(static_first ? handle : fixed)};
        if (limit == 4) {
            CHECK_THROWS_AS(shader.Run(), Shader::NotImplementedException);
        } else {
            shader.Run();
            CHECK(shader.Descriptor(static_first ? second : first).count == 4);
            CHECK(shader.Descriptor(static_first ? first : second).count == 1);
        }
    }
    SECTION("one condition used twice") {
        const Value twice{shader.Emit(Opcode::SelectU32, {near_split, entry(12), handle})};
        const Value other{shader.Emit(Opcode::SelectU32, {near_split, twice, entry(0)})};
        auto& sample{shader.Sample(other)};
        shader.Run();
        const auto& descriptor{shader.Descriptor(sample)};
        REQUIRE(descriptor.count == 4);
        CHECK(EvaluateTableElement(shader, descriptor, 0) == 0x1000);
        CHECK(EvaluateTableElement(shader, descriptor, 1) == 0x100c);
    }
}

TEST_CASE("Handle tracking skips the floating-point math a reused register leads to",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.insertion_block = &shader.left;
    const Value handle{shader.Storage(0)};
    shader.insertion_block = &shader.right;
    const Value word{shader.Emit(Opcode::GetCbufU32, {Value{3U}, Value{0x10U}})};
    const Value sum{
        shader.Emit(Opcode::FPAdd32, {shader.Emit(Opcode::BitCastF32U32, {word}), Value{1.0f}})};
    const Value reused{shader.Emit(Opcode::BitCastU32F32, {sum})};
    auto& sample{shader.Sample(shader.Phi(handle, reused))};
    shader.Run();

    CHECK(shader.Descriptor(sample).handle_program != ~0U);
    CHECK(shader.Evaluate(sample) == 0x1234);
}

TEST_CASE("A spilled shared index reads its handle table as a descriptor array",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.env.cbuf_values = {{{6, 0}, 0x123}, {{2, 0x570}, 0x24000000}};
    shader.env.expected_handle = 0x24000123;
    const Value per_invocation{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
    const Value index{shader.Emit(Opcode::LoadStorage32, {Value{0U}, per_invocation})};
    shader.Emit(Opcode::WriteSharedU32, {Value{0U}, index});
    const Value spilled{shader.Emit(Opcode::LoadSharedU32, {Value{0U}})};
    const Value table_offset{shader.Emit(Opcode::IMul32, {spilled, Value{96U}})};
    const Value table{shader.Emit(Opcode::GetCbufU32, {Value{6U}, table_offset})};
    const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{2U}, Value{0x570U}})};
    auto& sample{shader.Sample(shader.Emit(Opcode::BitwiseOr32, {table, sampler}))};
    shader.Run();

    const auto& descriptor{shader.Descriptor(sample)};
    CHECK(descriptor.handle_program != ~0U);
    CHECK(descriptor.count == 64);
    CHECK(descriptor.size_shift == 0);
    REQUIRE_FALSE(sample.Arg(0).IsEmpty());
    const auto* selection{sample.Arg(0).InstRecursive()};
    REQUIRE(selection->GetOpcode() == Opcode::UMin32);
    CHECK(selection->Arg(0).Resolve() == index.Resolve());
    CHECK(selection->Arg(1).U32() == 63);
    const auto evaluate = [&](u32 element) {
        const auto result{Shader::EvaluateHandleProgram(
            shader.program.info.handle_programs[descriptor.handle_program],
            [&](u32 bank, u32 offset) -> u32 {
                if (bank == 6) {
                    return 0x1000 + offset;
                }
                if (bank == 2 && offset == 0x570) {
                    return 0x24000000;
                }
                return 0;
            },
            [](u32, u32) -> u32 { return 0; }, element)};
        REQUIRE(result.has_value());
        return *result;
    };
    CHECK(evaluate(0) == 0x24001000U);
    CHECK(evaluate(3) == 0x24001000U + 3U * 96U);
    CHECK(evaluate(63) == 0x24001000U + 63U * 96U);
}

TEST_CASE("A size query takes its type from the other uses of its handle",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    const Value handle{shader.Storage(0)};
    IR::IREmitter ir{shader.block};
    IR::Inst& query{*ir.ImageQueryDimension(handle, ir.Imm32(0U), ir.Imm1(true)).Inst()};
    const auto write = [&](Shader::TextureType type) {
        IR::TextureInstInfo flags{};
        flags.type.Assign(type);
        ir.ImageWrite(handle, ir.CompositeConstruct(ir.Imm32(0U), ir.Imm32(0U), ir.Imm32(0U)),
                      ir.CompositeConstruct(ir.Imm32(0U), ir.Imm32(0U), ir.Imm32(0U),
                                            ir.Imm32(0U)),
                      flags);
    };

    SECTION("an image write") {
        write(Shader::TextureType::Color3D);
        shader.Run();
        CHECK(query.Flags<IR::TextureInstInfo>().type.Value() == Shader::TextureType::Color3D);
    }
    SECTION("a sample wins over an image write") {
        write(Shader::TextureType::ColorArray2D);
        shader.Sample(handle, Shader::TextureType::ColorCube);
        shader.Run();
        CHECK(query.Flags<IR::TextureInstInfo>().type.Value() == Shader::TextureType::ColorCube);
    }
}

TEST_CASE("A 1D fetch through a computed handle is a texel buffer unless only an image fits",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.env.nvn_hle = true;
    const Value handle{shader.Storage(0)};
    IR::IREmitter ir{shader.block};
    const auto fetch = [&](const IR::U32& lod) -> IR::Inst& {
        IR::TextureInstInfo flags{};
        flags.type.Assign(Shader::TextureType::Color1D);
        return *ir.ImageFetch(handle, ir.Imm32(0U), {}, lod, {}, flags).Inst();
    };
    const auto type_of = [](const IR::Inst& inst) {
        return inst.Flags<IR::TextureInstInfo>().type.Value();
    };
    IR::Inst& level_zero{fetch(ir.Imm32(0U))};

    SECTION("a level 0 fetch") {
        shader.Run();
        CHECK(type_of(level_zero) == Shader::TextureType::Buffer);
        CHECK(shader.program.info.texture_buffer_descriptors.size() == 1);
        CHECK(shader.program.info.texture_descriptors.empty());
    }
    SECTION("a fetch that selects a level") {
        IR::Inst& other_level{fetch(IR::U32{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})})};
        shader.Run();
        CHECK(type_of(level_zero) == Shader::TextureType::Color1D);
        CHECK(type_of(other_level) == Shader::TextureType::Color1D);
        CHECK(shader.program.info.texture_buffer_descriptors.empty());
    }
    SECTION("a sample of the same handle") {
        shader.Sample(handle, Shader::TextureType::Color1D);
        shader.Run();
        CHECK(type_of(level_zero) == Shader::TextureType::Color1D);
        CHECK(shader.program.info.texture_buffer_descriptors.empty());
    }
}


TEST_CASE("Deep computed handle expressions terminate before exhausting the host stack",
          "[video_core][texture_handles]") {
    {
        HandleProgram shader;
        shader.handle_table_arrays = false;
        Value handle{shader.Storage(0)};
        for (u32 i = 0; i < 16; ++i) {
            handle = shader.Emit(Opcode::IAdd32, {handle, Value{1U}});
        }
        auto& sample{shader.Sample(handle)};
        shader.Run();
        CHECK(shader.Evaluate(sample) == 0x1244);
    }
    {
        HandleProgram shader;
        shader.handle_table_arrays = false;
        Value handle{shader.Storage(0)};
        for (u32 i = 0; i < 512; ++i) {
            handle = shader.Emit(Opcode::BitwiseAnd32, {handle, Value{0xfffffff0U}});
        }
        shader.Sample(handle);
        CHECK_THROWS_AS(shader.Run(), Shader::NotImplementedException);
    }
    {
        HandleProgram shader;
        Value handle{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
        for (u32 i = 0; i < 512; ++i) {
            handle = shader.Emit(Opcode::BitwiseAnd32, {handle, Value{0xfffffff0U}});
        }
        shader.Sample(handle);
        CHECK_THROWS_AS(shader.Run(), Shader::NotImplementedException);
    }
    {
        HandleProgram shader;
        auto& sample{shader.Sample(shader.Storage(0))};
        shader.Run();
        CHECK(shader.Evaluate(sample) == 0x1234);
    }
}


TEST_CASE("Truncated legacy texture handle search cannot use an unrelated shallow constant",
          "[video_core][texture_handles]") {
    HandleProgram shader;
    shader.handle_table_arrays = false;
    const Value shallow{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{0U}})};
    Value deep{shader.Storage(0)};
    for (u32 i = 0; i < 512; ++i) {
        deep = shader.Emit(Opcode::BitwiseAnd32, {deep, Value{0xfffffff0U}});
    }
    const Value pair{shader.Emit(Opcode::CompositeConstructU32x2, {shallow, deep})};
    const Value address{shader.Emit(Opcode::PackUint2x32, {pair})};
    const Value handle{shader.Emit(Opcode::LoadGlobal32, {address})};
    shader.Sample(handle);
    CHECK_THROWS_AS(shader.Run(), Shader::NotImplementedException);
}

TEST_CASE("NVN handle merges retain a broadcast texture when both arms apply one sampler",
          "[video_core][texture_handles][nvn]") {
    enum class Form { Ordered, Reversed, DifferentSampler, DifferentGuard, SameGuard };
    const Form form = GENERATE(Form::Ordered, Form::Reversed, Form::DifferentSampler,
                               Form::DifferentGuard, Form::SameGuard);
    const bool reversed{form == Form::Reversed};
    HandleProgram shader;
    shader.env.nvn_hle = true;
    shader.env.cbuf_values[{0, 272}] = 0xabc;
    shader.env.cbuf_values[{0, 276}] = 0xabc;
    IR::Block nested{shader.pool};
    IR::Block join{shader.pool};
    IR::Block end{shader.pool};
    shader.block.AddBranch(&shader.left);
    shader.block.AddBranch(&shader.merge);
    shader.left.AddBranch(&shader.merge);
    shader.merge.AddBranch(&shader.right);
    shader.merge.AddBranch(&end);
    shader.right.AddBranch(&nested);
    shader.right.AddBranch(&join);
    nested.AddBranch(&join);
    join.AddBranch(&end);
    shader.program.blocks = {&shader.block, &shader.left, &shader.merge, &shader.right,
                             &nested, &join, &end};
    shader.program.post_order_blocks = {&end, &join, &nested, &shader.right, &shader.merge,
                                        &shader.left, &shader.block};

    const auto phi = [&](IR::Block* a, Value x, IR::Block* b, Value y) {
        const Value merged{shader.Emit(Opcode::Phi)};
        merged.Inst()->SetFlags(IR::Type::U32);
        merged.Inst()->AddPhiOperand(reversed ? b : a, reversed ? y : x);
        merged.Inst()->AddPhiOperand(reversed ? a : b, reversed ? x : y);
        return merged;
    };
    const auto combine = [&](Value word, u32 offset) {
        const Value sampler{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{offset}})};
        return reversed ? shader.Emit(Opcode::BitwiseOr32, {sampler, word})
                        : shader.Emit(Opcode::BitwiseOr32, {word, sampler});
    };
    const Value low{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{16U}})};
    const Value high{shader.Emit(Opcode::GetCbufU32, {Value{0U}, Value{20U}})};
    const Value pair{shader.Emit(Opcode::CompositeConstructU32x2, {low, high})};
    const Value pointer{shader.Emit(Opcode::PackUint2x32, {pair})};
    const Value load{shader.Emit(Opcode::LoadGlobal32, {pointer})};
    const Value texture{shader.Emit(Opcode::ShuffleIndex, {load, Value{0U}, Value{31U}, Value{0U}})};
    const Value lane{shader.Emit(Opcode::GetRegister, {Value{IR::Reg::R0}})};
    const Value first{shader.Emit(Opcode::INotEqual, {lane, Value{0U}})};
    const Value other{shader.Emit(Opcode::INotEqual, {lane, Value{1U}})};
    const Value inverse{shader.Emit(Opcode::LogicalNot, {first})};
    shader.Emit(Opcode::ConditionRef, {first});
    shader.insertion_block = &shader.left;
    const Value applied{combine(texture, 272)};
    auto& before = shader.Sample(applied);
    shader.insertion_block = &shader.merge;
    const Value incoming{phi(&shader.block, texture, &shader.left, applied)};
    const Value guard{form == Form::DifferentGuard ? other
                       : form == Form::SameGuard   ? first
                                                   : inverse};
    shader.Emit(Opcode::ConditionRef, {guard});
    shader.insertion_block = &shader.right;
    const Value repeated{combine(incoming, form == Form::DifferentSampler ? 276 : 272)};
    auto& inside = shader.Sample(repeated);
    shader.Emit(Opcode::ConditionRef, {other});
    shader.insertion_block = &nested;
    auto& inner = shader.Sample(repeated);
    shader.insertion_block = &end;
    auto& after = shader.Sample(phi(&shader.merge, incoming, &join, repeated));
    shader.Run();

    const u32 index{shader.Descriptor(before).handle_program};
    REQUIRE(index < shader.program.info.handle_programs.size());
    CHECK((shader.Descriptor(inside).handle_program == index) == (form != Form::DifferentSampler));
    CHECK((shader.Descriptor(inner).handle_program == index) == (form != Form::DifferentSampler));
    CHECK((shader.Descriptor(after).handle_program == index) ==
          (form == Form::Ordered || form == Form::Reversed));
    const auto uniform = [](u32 bank, u32 offset) {
        CHECK(bank == 0);
        if (offset == 272) {
            return 0x20300000U;
        }
        REQUIRE((offset == 16 || offset == 20));
        return offset == 16 ? 0x1000U : 3U;
    };
    const auto storage = [](u32) { return VideoCommon::Nvn::HandleProgramBuffer{}; };
    const auto read = [](u64 address) -> std::optional<u32> {
        CHECK(address == 0x300001000ULL);
        return 0x54321U;
    };
    CHECK(VideoCommon::Nvn::EvaluateHandleProgram(shader.program.info.handle_programs[index], 16,
                                                 uniform, storage, read) == 0x20354321U);
}
