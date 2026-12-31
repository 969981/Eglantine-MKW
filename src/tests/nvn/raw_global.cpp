// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/bindless_table.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/raw_coverage_layout.h"
#include "shader_recompiler/runtime_info.h"
#include "tests/temp_path.h"
#include "video_core/nvn/shader/nvn_program_map.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"

namespace {

using namespace VideoCommon::Nvn;

enum Size : u64 { B32 = 4, B64 = 5 };

constexpr u64 Ldc(u32 rd, u32 offset, Size size) {
    return 0xef90000000000000ULL | rd | (u64{0xff} << 8) | (u64{offset} << 20) | (u64{size} << 48);
}
constexpr u64 LdgE(u32 rd, u32 ra, u32 offset, Size size) {
    return 0xeed0000000000000ULL | rd | (u64{ra} << 8) | (u64{offset} << 20) | (u64{1} << 45) |
           (u64{size} << 48);
}
constexpr u64 StgE(u32 rdata, u32 ra, u32 offset, Size size) {
    return 0xeed8000000000000ULL | rdata | (u64{ra} << 8) | (u64{offset} << 20) | (u64{1} << 45) |
           (u64{size} << 48);
}
constexpr u64 Exit = 0xe30000000007000fULL;

class VertexEnvironment final : public Shader::Environment {
public:
    explicit VertexEnvironment(std::span<const u64> program) {
        stage = Shader::Stage::VertexB;
        start_address = 0;
        is_proprietary_driver = true;
        code.push_back(0);
        for (const u64 instruction : program) {
            if ((code.size() * sizeof(u64)) % 32 == 0) {
                code.push_back(0);
            }
            code.push_back(instruction);
        }
        code.push_back(0);
    }
    u64 ReadInstruction(u32 address) override {
        return address / 8 < code.size() ? code[address / 8] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 2;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

struct Translated {
    NvnShaderPools pools;
    Shader::IR::Program program;

    [[nodiscard]] size_t Count(Shader::IR::Opcode opcode) const {
        size_t count = 0;
        for (const Shader::IR::Block* block : program.post_order_blocks) {
            for (const Shader::IR::Inst& inst : block->Instructions()) {
                count += inst.GetOpcode() == opcode ? 1 : 0;
            }
        }
        return count;
    }
};

std::unique_ptr<Translated> Translate(std::span<const u64> program, bool raw_global_memory) {
    VertexEnvironment env{program};
    auto result = std::make_unique<Translated>();
    Shader::Maxwell::Flow::CFG cfg(env, result->pools.flow_block, env.StartAddress(), false);
    Shader::HostTranslateInfo host_info = MakeReferenceHostInfo();
    host_info.nvn_raw_global_memory = raw_global_memory;
    result->program = Shader::Maxwell::TranslateProgram(result->pools.inst, result->pools.block,
                                                        env, cfg, host_info);
    return result;
}

std::vector<u32> Emit(Translated& translated, bool profile_raw_global_memory) {
    Shader::Profile profile = MakeReferenceProfile();
    profile.support_descriptor_aliasing = true;
    profile.support_raw_global_memory = profile_raw_global_memory;
    Shader::RuntimeInfo runtime_info;
    runtime_info.previous_stage_stores.mask.set();
    Shader::Backend::Bindings bindings;
    std::vector<u32> words =
        Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, translated.program, bindings);
    REQUIRE(words.size() > 5);
    return words;
}

std::string FindSpirvValOnPath() {
#ifdef _WIN32
    constexpr char separator = ';';
    constexpr std::string_view name = "spirv-val.exe";
#else
    constexpr char separator = ':';
    constexpr std::string_view name = "spirv-val";
#endif
    const char* const path = std::getenv("PATH");
    if (path == nullptr) {
        return {};
    }
    std::string_view rest{path};
    while (!rest.empty()) {
        const size_t end = rest.find(separator);
        const std::string_view dir = rest.substr(0, end);
        if (!dir.empty()) {
            std::filesystem::path candidate{std::string{dir}};
            candidate /= name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                return candidate.string();
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(end + 1);
    }
    return {};
}

bool ValidSpirv(std::span<const u32> words) {
    const char* configured = std::getenv("EDEN_NVN_SPIRV_VAL");
    const bool explicit_tool = configured != nullptr && *configured != '\0';
    const std::string tool = explicit_tool ? configured : FindSpirvValOnPath();
    if (tool == "none") {
        return true;
    }
    if (tool.empty()) {
        WARN("spirv-val is not on PATH; SPIR-V was not validated (set EDEN_NVN_SPIRV_VAL)");
        return true;
    }
    if (!std::filesystem::exists(tool)) {
        UNSCOPED_INFO("EDEN_NVN_SPIRV_VAL names a missing file: " << tool);
        return false;
    }
    const std::filesystem::path path = Tests::UniqueTempPath("nvn_raw_global_test", ".spv");
    {
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        REQUIRE(file != nullptr);
        std::fwrite(words.data(), sizeof(u32), words.size(), file);
        std::fclose(file);
    }
    const std::filesystem::path log = path.string() + ".log";
    std::string command = "\"" + tool + "\" --target-env vulkan1.3 --uniform-buffer-standard-layout \"" +
                          path.string() + "\" > \"" + log.string() + "\" 2>&1";
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    const int code = std::system(command.c_str());
    if (code != 0) {
        std::FILE* file = std::fopen(log.string().c_str(), "rb");
        std::string message(512, '\0');
        if (file != nullptr) {
            message.resize(std::fread(message.data(), 1, message.size(), file));
            std::fclose(file);
        }
        UNSCOPED_INFO("spirv-val: " << message);
    } else {
        std::filesystem::remove(path);
    }
    std::filesystem::remove(log);
    return code == 0;
}

struct ModuleFacts {
    bool physical_storage_capability{};
    bool directory_word{};
    u32 addressing_model{~0u};
    u32 convert_u_to_ptr{};
    u32 physical_pointer_types{};
    bool malformed{};
};

ModuleFacts Scan(std::span<const u32> words) {
    constexpr u32 OpMemoryModel = 14;
    constexpr u32 OpCapability = 17;
    constexpr u32 OpTypePointer = 32;
    constexpr u32 OpConstant = 43;
    constexpr u32 OpConvertUToPtr = 120;
    constexpr u32 CapabilityPhysicalStorageBufferAddresses = 5347;
    constexpr u32 StorageClassPhysicalStorageBuffer = 5349;
    ModuleFacts facts;
    for (size_t i = 5; i < words.size();) {
        const u32 count = words[i] >> 16;
        const u32 opcode = words[i] & 0xffff;
        if (count == 0 || count > words.size() - i) {
            facts.malformed = true;
            break;
        }
        if (opcode == OpCapability && count >= 2 &&
            words[i + 1] == CapabilityPhysicalStorageBufferAddresses) {
            facts.physical_storage_capability = true;
        } else if (opcode == OpMemoryModel && count >= 2) {
            facts.addressing_model = words[i + 1];
        } else if (opcode == OpConstant && count == 4 &&
                   words[i + 3] == Shader::Profile::RAW_GLOBAL_DIRECTORY_OFFSET / 4) {
            facts.directory_word = true;
        } else if (opcode == OpConvertUToPtr) {
            ++facts.convert_u_to_ptr;
        } else if (opcode == OpTypePointer && count >= 3 &&
                   words[i + 2] == StorageClassPhysicalStorageBuffer) {
            ++facts.physical_pointer_types;
        }
        i += count;
    }
    return facts;
}

constexpr std::array<u64, 4> POINTER_THROUGH_TABLE{
    Ldc(4, 0x110, B64),
    LdgE(6, 4, 0, B64),
    StgE(8, 6, 0, B32),
    Exit,
};

constexpr std::array<u64, 5> TWO_ACCESSES_THROUGH_TABLE{
    Ldc(4, 0x110, B64),
    LdgE(6, 4, 0, B64),
    StgE(8, 6, 0, B32),
    StgE(8, 6, 4, B32),
    Exit,
};

constexpr std::array<u64, 4> POINTER_BEFORE_BASE{
    Ldc(4, 0x110, B64),
    LdgE(6, 4, 0xfffff8, B64),
    StgE(8, 6, 0, B32),
    Exit,
};

constexpr std::array<u64, 4> TRACKED_ONLY{
    Ldc(4, 0x110, B64),
    LdgE(2, 4, 0, B32),
    StgE(2, 4, 4, B32),
    Exit,
};

}

TEST_CASE("NVN raw global memory: an address read from memory is not a storage buffer", "[nvn][shaders]") {
    using Shader::IR::Opcode;
    SECTION("off: Eglantine's pass keeps the store through the loaded pointer global") {
        const auto translated = Translate(POINTER_THROUGH_TABLE, false);
        CHECK(translated->Count(Opcode::LoadStorage64) == 1);
        CHECK(translated->Count(Opcode::WriteStorage32) == 0);
        CHECK(translated->Count(Opcode::WriteGlobal32) == 1);
        CHECK_FALSE(translated->program.info.uses_raw_global_memory);
        CHECK_FALSE(translated->program.info.stores_raw_global_memory);
    }
    SECTION("on: the load keeps its storage buffer, the store stays raw global memory") {
        const auto translated = Translate(POINTER_THROUGH_TABLE, true);
        CHECK(translated->Count(Opcode::LoadStorage64) == 1);
        CHECK(translated->Count(Opcode::WriteStorage32) == 0);
        CHECK(translated->Count(Opcode::WriteGlobal32) == 1);
        const Shader::Info& info = translated->program.info;
        CHECK(info.nvn_raw_global_memory);
        CHECK(info.uses_raw_global_memory);
        CHECK(info.stores_raw_global_memory);
        CHECK((info.constant_buffer_mask & 1u) != 0);
        CHECK(info.constant_buffer_used_sizes[0] >= 0x1000);
        REQUIRE(info.raw_pointers.size() == 1);
        CHECK(info.raw_pointers[0] ==
              Shader::RawPointerDescriptor{.cbuf_index = 0, .cbuf_offset = 0x110, .load_offset = 0});
    }
    SECTION("on: a pointer loaded from below its base keeps the negative offset") {
        const auto translated = Translate(POINTER_BEFORE_BASE, true);
        const Shader::Info& info = translated->program.info;
        REQUIRE(info.raw_pointers.size() == 1);
        CHECK(info.raw_pointers[0] ==
              Shader::RawPointerDescriptor{.cbuf_index = 0, .cbuf_offset = 0x110, .load_offset = -8});
    }
    SECTION("on: accesses with a known c0 storage buffer base are still tracked") {
        const auto translated = Translate(TRACKED_ONLY, true);
        CHECK(translated->Count(Opcode::LoadStorage32) == 1);
        CHECK(translated->Count(Opcode::WriteStorage32) == 1);
        CHECK(translated->Count(Opcode::LoadGlobal32) == 0);
        CHECK(translated->Count(Opcode::WriteGlobal32) == 0);
        CHECK_FALSE(translated->program.info.uses_raw_global_memory);
        CHECK(translated->program.info.raw_pointers.empty());
    }
}

TEST_CASE("NVN raw global memory: only shaders with several accesses remember a range",
          "[nvn][shaders]") {
    const auto one = Translate(POINTER_THROUGH_TABLE, true);
    CHECK(one->program.info.uses_raw_global_memory);
    CHECK_FALSE(one->program.info.raw_global_last_hit);
    const auto two = Translate(TWO_ACCESSES_THROUGH_TABLE, true);
    CHECK(two->program.info.uses_raw_global_memory);
    CHECK(two->program.info.raw_global_last_hit);
    const std::vector<u32> words = Emit(*two, true);
    CHECK_FALSE(Scan(words).malformed);
    CHECK(ValidSpirv(words));
    CHECK_FALSE(Translate(TWO_ACCESSES_THROUGH_TABLE, false)->program.info.raw_global_last_hit);
}

TEST_CASE("NVN raw global memory: one holder read at several offsets lists each pointer",
          "[nvn][shaders]") {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    const auto emit = [&](IR::Opcode opcode, std::initializer_list<IR::Value> args) {
        block.AppendNewInst(opcode, args);
        return IR::Value{&block.back()};
    };
    const auto offset_by = [&](const IR::Value& value, u32 offset) {
        return emit(IR::Opcode::IAdd32, {value, IR::Value{offset}});
    };
    const auto store_through = [&](const IR::Value& low, const IR::Value& high) {
        const IR::Value holder{emit(IR::Opcode::CompositeConstructU32x2, {low, high})};
        const IR::Value pointer{emit(IR::Opcode::LoadGlobal64,
                                     {emit(IR::Opcode::PackUint2x32, {holder})})};
        emit(IR::Opcode::WriteGlobal32,
             {emit(IR::Opcode::PackUint2x32, {pointer}), IR::Value{0U}});
    };
    const IR::Value low{emit(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0x800U}})};
    const IR::Value high{emit(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0x804U}})};
    const auto run = [&] {
        VertexEnvironment env{std::span<const u64>{}};
        Shader::HostTranslateInfo host_info = MakeReferenceHostInfo();
        host_info.nvn_raw_global_memory = true;
        Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host_info);
        std::vector<s32> offsets;
        for (const Shader::RawPointerDescriptor& pointer : program.info.raw_pointers) {
            if (pointer.cbuf_offset == 0x800 &&
                pointer.load_offset != Shader::RawPointerDescriptor::NO_LOAD) {
                offsets.push_back(pointer.load_offset);
            }
        }
        std::ranges::sort(offsets);
        return offsets;
    };

    SECTION("a select between two offsets") {
        const IR::Value condition{emit(IR::Opcode::UndefU1, {})};
        store_through(emit(IR::Opcode::SelectU32, {condition, offset_by(low, 8), offset_by(low, 16)}),
                      high);
        CHECK(run() == std::vector<s32>{8, 16});
    }
    SECTION("a loop that advances the holder") {
        const IR::Value phi{emit(IR::Opcode::Phi, {})};
        phi.Inst()->SetFlags(IR::Type::U32);
        const IR::Value next{offset_by(phi, 8)};
        phi.Inst()->AddPhiOperand(&block, low);
        phi.Inst()->AddPhiOperand(&block, next);
        store_through(phi, high);
        CHECK(run() == std::vector<s32>{0});
    }
}

TEST_CASE("NVN raw global memory: emission through PhysicalStorageBuffer64", "[nvn][shaders]") {
    SECTION("profile support: capability, addressing model, pointer conversions") {
        auto translated = Translate(POINTER_THROUGH_TABLE, true);
        const std::vector<u32> words = Emit(*translated, true);
        CHECK(ValidSpirv(words));
        const ModuleFacts facts = Scan(words);
        CHECK_FALSE(facts.malformed);
        CHECK(facts.physical_storage_capability);
        CHECK(facts.directory_word);
        CHECK(facts.addressing_model == 5348);
        CHECK(facts.convert_u_to_ptr >= 1);
        CHECK(facts.physical_pointer_types >= 1);
    }
    SECTION("no profile support: the c0 storage buffer table fallback, logical addressing") {
        auto translated = Translate(POINTER_THROUGH_TABLE, true);
        const ModuleFacts facts = Scan(Emit(*translated, false));
        CHECK_FALSE(facts.malformed);
        CHECK_FALSE(facts.physical_storage_capability);
        CHECK_FALSE(facts.directory_word);
        CHECK(facts.addressing_model == 0);
        CHECK(facts.convert_u_to_ptr == 0);
    }
    SECTION("no raw access: the module is the same with the switches on and off") {
        auto on = Translate(TRACKED_ONLY, true);
        auto off = Translate(TRACKED_ONLY, false);
        const std::vector<u32> with_flags = Emit(*on, true);
        const std::vector<u32> without_flags = Emit(*off, false);
        CHECK(with_flags == without_flags);
        CHECK_FALSE(Scan(with_flags).physical_storage_capability);
    }
}

TEST_CASE("NVN raw fragment reads search only after a private range miss",
          "[nvn][shaders][raw_global]") {
    namespace IR = Shader::IR;
    Translated translated{};
    IR::Block block{translated.pools.inst};
    IR::IREmitter ir{block};
    auto& program = translated.program;
    program.stage = Shader::Stage::Fragment;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.nvn_raw_global_memory = true;
    program.info.raw_coverage = true;
    const auto first = ir.LoadGlobal32(ir.Imm64(u64{0x1000}));
    u32 expected = 0;
    SECTION("one read needs no cache") {}
    SECTION("all three load widths share the last hit") {
        (void)ir.LoadGlobal64(ir.Imm64(u64{0x1008}));
        (void)ir.LoadGlobal128(ir.Imm64(u64{0x1010}));
        expected = 3;
    }
    SECTION("writes retain the shared translation helper") {
        ir.WriteGlobal32(ir.Imm64(u64{0x1004}), first);
    }
    VertexEnvironment env{std::span<const u64>{}};
    Shader::Optimization::CollectShaderInfoPass(env, program);
    const auto words = Emit(translated, true);
    REQUIRE_FALSE(Scan(words).malformed);
    CHECK(ValidSpirv(words));
    constexpr u32 OpFunction = 54;
    constexpr u32 OpFunctionCall = 57;
    constexpr u32 OpLabel = 248;
    constexpr u32 OpBranchConditional = 250;
    constexpr u32 InlineControl = 1;
    u32 guarded_calls = 0;
    bool inline_function = false;
    u32 current_label = 0;
    u32 miss_label = 0;
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
        const u32 opcode = words[i] & 0xffff;
        if (opcode == OpFunction) {
            inline_function = words[i + 3] == InlineControl;
            miss_label = 0;
        } else if (opcode == OpLabel) {
            current_label = words[i + 1];
        } else if (inline_function && opcode == OpBranchConditional) {
            miss_label = words[i + 3];
        } else if (inline_function && opcode == OpFunctionCall) {
            CHECK(current_label == miss_label);
            ++guarded_calls;
            inline_function = false;
        }
    }
    CHECK(guarded_calls == expected);
}

TEST_CASE("NVN fragment tests run early when miss reports are the only writes",
          "[nvn][shaders][raw_global]") {
    namespace IR = Shader::IR;
    Translated translated{};
    IR::Block block{translated.pools.inst};
    IR::IREmitter ir{block};
    auto& program = translated.program;
    program.stage = Shader::Stage::Fragment;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.nvn_raw_global_memory = true;
    program.info.raw_coverage = true;
    const auto value = ir.LoadGlobal32(ir.Imm64(u64{0x1000}));
    Shader::RuntimeInfo runtime_info;
    runtime_info.previous_stage_stores.mask.set();
    bool early = false;
    SECTION("reads that can only report a miss") {
        early = true;
    }
    SECTION("an alpha test that always passes") {
        runtime_info.alpha_test_func = Shader::CompareFunction::Always;
        early = true;
    }
    SECTION("no reporter leaves the choice to the driver") {
        program.info.raw_coverage = false;
    }
    SECTION("a guest write") {
        ir.WriteGlobal32(ir.Imm64(u64{0x1004}), value);
    }
    SECTION("a discard") {
        ir.DemoteToHelperInvocation();
    }
    SECTION("a depth output") {
        ir.SetFragDepth(ir.Imm32(0.5f));
    }
    SECTION("a sample mask output") {
        ir.SetSampleMask(value);
    }
    SECTION("an alpha test") {
        runtime_info.alpha_test_func = Shader::CompareFunction::Greater;
    }
    SECTION("alpha to coverage") {
        runtime_info.alpha_to_coverage = true;
    }
    VertexEnvironment env{std::span<const u64>{}};
    Shader::Optimization::CollectShaderInfoPass(env, program);
    Shader::Profile profile = MakeReferenceProfile();
    profile.support_descriptor_aliasing = true;
    profile.support_raw_global_memory = true;
    Shader::Backend::Bindings bindings;
    const std::vector<u32> words =
        Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, program, bindings);
    REQUIRE_FALSE(Scan(words).malformed);
    CHECK(ValidSpirv(words));
    constexpr u32 OpExecutionMode = 16;
    constexpr u32 EarlyFragmentTests = 9;
    bool found = false;
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
        found |= (words[i] & 0xffff) == OpExecutionMode && words[i + 2] == EarlyFragmentTests;
    }
    CHECK(found == early);
}

TEST_CASE("NVN raw global directory narrows sorted ranges and retains holes",
          "[nvn][raw_global][raw_directory]") {
    using Vulkan::Nvn::MakeRawGlobalDirectory;
    using Vulkan::Nvn::RawGlobalRange;
    std::vector<RawGlobalRange> entries;
    for (u64 i = 0; i < 1024; ++i) {
        const u64 gap = i >= 512 ? 0x400000 : 0;
        entries.push_back({0x11'ffbe'3000 + i * 0x10000 + gap, 0x400000 + i * 0x20000, 0x3000});
    }
    entries.back().size = 0x100000;
    SECTION("an offset table, masked addresses, empty buckets and a long final range") {}
    SECTION("two widely separated groups with different bucket sizes") {
        for (size_t i = 512; i < entries.size(); ++i) {
            entries[i].guest = 0x7000'0000'0000'0000 + (i - 512) * 0x100000;
        }
    }
    SECTION("the final range crosses into a half with no starting addresses") {
        const u64 delta = 0x20'0000'0000 - (entries.back().guest + 0x80000);
        for (auto& entry : entries) {
            entry.guest += delta;
        }
    }
    SECTION("small, unrepresentable and skewed tables keep the full search") {
        CHECK(MakeRawGlobalDirectory(std::span{entries}.first(511)).Header() == 0);
        entries.back().guest = 0x7fff'ffff'ffff'0000;
        entries[entries.size() - 2].guest = 0x3fff'ffff'ffff'0000;
        CHECK(MakeRawGlobalDirectory(entries).Header() == 0);
        entries.resize(65536);
        CHECK(MakeRawGlobalDirectory(entries).Header() == 0);
        return;
    }
    SECTION("the final mapped byte may be the last address but may not wrap") {
        const u64 delta = ~u64{0} - entries.back().guest - (entries.back().size - 1);
        for (auto& entry : entries) {
            entry.guest += delta;
        }
        REQUIRE(MakeRawGlobalDirectory(entries).Header() != 0);
        ++entries.back().size;
        CHECK(MakeRawGlobalDirectory(entries).Header() == 0);
        return;
    }
    {
        const auto directory = MakeRawGlobalDirectory(entries);
        REQUIRE(directory.mask == 511);
        REQUIRE(directory.SizeBytes() == 4096);
        std::vector<u8> bytes(directory.SizeBytes() + 8, 0x5a);
        directory.Write(entries, std::span{bytes}.first(directory.SizeBytes()));
        CHECK(std::all_of(bytes.end() - 8, bytes.end(), [](u8 value) { return value == 0x5a; }));
        Vulkan::Nvn::RawTableBuffer table;
        table.count = static_cast<u32>(entries.size());
        table.directory = directory.Header();
        std::array<u8, 4096> bank{};
        const auto word = [&] {
            u32 header;
            std::memcpy(&header, bank.data() + 0xf04, sizeof(header));
            return header;
        };
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0, bank);
        const u32 header = word();
        REQUIRE((header & 63) == directory.shifts[0]);
        REQUIRE(((header >> 6) & 63) == directory.shifts[1]);
        REQUIRE(((header >> 12) & 63) == directory.split_bit);
        REQUIRE((header >> 18) == directory.mask);
        Vulkan::Nvn::WriteRawGlobalTable(nullptr, 0, bank);
        CHECK(word() == 0);
        const auto translate = [&](u64 guest, size_t low, size_t high) -> u64 {
            const auto it = std::upper_bound(
                entries.begin() + low, entries.begin() + high, guest,
                [](u64 address, const RawGlobalRange& range) { return address < range.guest; });
            if (it == entries.begin()) {
                return 0;
            }
            const auto& range = *(it - 1);
            const u64 offset = guest - range.guest;
            return offset < range.size ? range.device + offset : 0;
        };
        const auto check = [&](u64 guest) {
            const u32 half = static_cast<u32>(guest >> ((header >> 12) & 63)) & 1;
            const u32 shift = (header >> (6 * half)) & 63;
            const u32 mask = header >> 18;
            const u32 slot = half * (mask + 1) + (static_cast<u32>(guest >> shift) & mask);
            u32 bounds;
            std::memcpy(&bounds, bytes.data() + slot * sizeof(bounds), sizeof(bounds));
            const u32 low = bounds & 0xffff;
            const u32 high = bounds >> 16;
            REQUIRE(low <= high);
            REQUIRE(high <= entries.size());
            REQUIRE(high - low <= entries.size() / 8);
            CHECK(translate(guest, low, high) == translate(guest, 0, entries.size()));
        };
        for (const auto& entry : entries) {
            check(entry.guest - 1);
            check(entry.guest);
            check(entry.guest + entry.size - 1);
            check(entry.guest + entry.size);
        }
        check(0);
        check(~u64{0});
        check(entries.front().guest + (u64{directory.mask + 1} << directory.shifts[0]));
        check(entries[511].guest + 0x200000);
        check(entries.back().guest + 0x80000);
        const u64 boundary =
            ((entries.back().guest + entries.back().size - 1) >> directory.split_bit)
            << directory.split_bit;
        check(boundary - 1);
        check(boundary);
    }
}

TEST_CASE("NVN raw global memory: address range table", "[nvn]") {
    using Vulkan::Nvn::RawGlobalRange;
    using Vulkan::Nvn::AppendRawGlobalRange;


    SECTION("ranges contiguous in both address spaces are merged") {
        std::vector<RawGlobalRange> ranges;
        AppendRawGlobalRange(ranges, 0x1000, 0x7000'0000, 0x1000);
        AppendRawGlobalRange(ranges, 0x2000, 0x7000'1000, 0x2000);
        AppendRawGlobalRange(ranges, 0x4000, 0x9000'0000, 0x1000);
        AppendRawGlobalRange(ranges, 0x9000, 0x9000'1000, 0x1000);
        AppendRawGlobalRange(ranges, 0xA000, 0x9000'2000, 0);
        REQUIRE(ranges.size() == 3);
        CHECK(ranges[0].guest == 0x1000);
        CHECK(ranges[0].device == 0x7000'0000);
        CHECK(ranges[0].size == 0x3000);
        CHECK(ranges[1].guest == 0x4000);
        CHECK(ranges[2].guest == 0x9000);
    }
    SECTION("a higher priority source cuts a lower one; the result is sorted and disjoint") {
        using Vulkan::Nvn::FlattenRawGlobalRanges;
        using Vulkan::Nvn::RawGlobalSource;
        const std::vector<RawGlobalSource> sources{
            {0x40000, 0xA000'0000, 0x1000, 1},
            {0x10000, 0x5000'0000, 0x10000, 0},
            {0x14000, 0x6000'0000, 0x2000, 1},
            {0x1F000, 0x7000'0000, 0x1000, 1},
        };
        const std::vector<RawGlobalRange> table = FlattenRawGlobalRanges(sources);
        REQUIRE(table.size() == 5);
        CHECK(table[0].guest == 0x10000);
        CHECK(table[0].device == 0x5000'0000);
        CHECK(table[0].size == 0x4000);
        CHECK(table[1].guest == 0x14000);
        CHECK(table[1].device == 0x6000'0000);
        CHECK(table[1].size == 0x2000);
        CHECK(table[2].guest == 0x16000);
        CHECK(table[2].device == 0x5000'6000);
        CHECK(table[2].size == 0x9000);
        CHECK(table[3].guest == 0x1F000);
        CHECK(table[3].device == 0x7000'0000);
        CHECK(table[3].size == 0x1000);
        CHECK(table[4].guest == 0x40000);
        CHECK(table[4].device == 0xA000'0000);

        for (size_t i = 1; i < table.size(); ++i) {
            CHECK(table[i - 1].guest + table[i - 1].size <= table[i].guest);
        }
    }
    SECTION("VRAM mirror alias replaces the imported-pool raw address") {
        using Vulkan::Nvn::FlattenRawGlobalRanges;
        using Vulkan::Nvn::RawGlobalSource;
        const std::vector<RawGlobalSource> sources{
            {0x10000, 0x8000'0000, 0x4000, 1},
            {0x10000, 0xA000'0000, 0x4000, 2},
        };
        const std::vector<RawGlobalRange> table = FlattenRawGlobalRanges(sources);
        REQUIRE(table.size() == 1);
        CHECK(table[0].guest == 0x10000);
        CHECK(table[0].device == 0xA000'0000);
        CHECK(table[0].size == 0x4000);
    }
    SECTION("sources of equal priority: the earlier one wins; empty sources are ignored") {
        using Vulkan::Nvn::FlattenRawGlobalRanges;
        using Vulkan::Nvn::RawGlobalSource;
        const std::vector<RawGlobalSource> sources{{0x1000, 0x8000, 0x2000, 1},
                                                   {0x2000, 0xC000, 0x2000, 1},
                                                   {0x9000, 0xB000, 0, 1}};
        const std::vector<RawGlobalRange> table = FlattenRawGlobalRanges(sources);
        REQUIRE(table.size() == 2);
        CHECK(table[0].guest == 0x1000);
        CHECK(table[0].device == 0x8000);
        CHECK(table[0].size == 0x2000);
        CHECK(table[1].guest == 0x3000);
        CHECK(table[1].device == 0xC000 + 0x1000);
        CHECK(table[1].size == 0x1000);
    }
    SECTION("hundreds of small pools inside a chunk keep every one reachable") {
        using Vulkan::Nvn::FlattenRawGlobalRanges;
        using Vulkan::Nvn::RawGlobalSource;
        std::vector<RawGlobalSource> sources{{0x1000'0000, 0x5000'0000, 0x1000'0000, 0}};
        for (u64 i = 0; i < 300; ++i) {
            sources.push_back({0x1000'0000 + i * 0x10000, 0x9000'0000 + i * 0x20000, 0x4000, 1});
        }
        const std::vector<RawGlobalRange> table = FlattenRawGlobalRanges(sources);
        CHECK(table.size() == 600);
        for (u64 i = 0; i < 300; ++i) {
            const auto it = std::ranges::find(table, 0x1000'0000 + i * 0x10000, &RawGlobalRange::guest);
            REQUIRE(it != table.end());
            CHECK(it->device == 0x9000'0000 + i * 0x20000);
            CHECK(it->size == 0x4000);
        }
    }
    SECTION("the driver bank header: count at 0xf00, table address at 0xf08, coverage ring at 0xf10") {
        Vulkan::Nvn::RawTableBuffer table;
        table.count = 7;
        table.address = 0x1234'5678'9ABC'DEF0;
        std::array<u8, 0x1000> bank{};
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0, bank);
        u32 count = 0;
        std::memcpy(&count, bank.data() + 0xF00, sizeof(count));
        CHECK(count == 7);
        u64 address = 0;
        std::memcpy(&address, bank.data() + 0xF08, sizeof(address));
        CHECK(address == 0x1234'5678'9ABC'DEF0);
        static_assert(Shader::Profile::RAW_GLOBAL_TABLE_OFFSET == 0xF00);
        static_assert(Shader::Profile::RAW_GLOBAL_TABLE_ADDRESS_OFFSET == 0xF08);
        static_assert(Shader::RawCoverage::BANK_RING_OFFSET == 0xF10);
        const auto zero_except_header = [&] {
            return std::all_of(bank.begin(), bank.begin() + 0xF00, [](u8 b) { return b == 0; }) &&
                   std::all_of(bank.begin() + 0xF10, bank.end(), [](u8 b) { return b == 0; });
        };
        CHECK(zero_except_header());
        {
            std::array<u8, 0x1000> filled;
            filled.fill(0x5A);
            Vulkan::Nvn::WriteRawGlobalTable(&table, 0, filled);
            CHECK(std::all_of(filled.begin(), filled.begin() + 0xF00,
                              [](u8 b) { return b == 0x5A; }));
            u32 filled_count = 0;
            std::memcpy(&filled_count, filled.data() + 0xF00, sizeof(filled_count));
            CHECK(filled_count == 7);
        }
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0xFEDC'BA98'7654'3210, bank);
        u64 ring = 0;
        std::memcpy(&ring, bank.data() + 0xF10, sizeof(ring));
        CHECK(ring == 0xFEDC'BA98'7654'3210);
        CHECK(std::all_of(bank.begin() + 0xF18, bank.end(), [](u8 b) { return b == 0; }));
        Vulkan::Nvn::WriteRawGlobalTable(nullptr, 0, bank);
        std::memcpy(&count, bank.data() + 0xF00, sizeof(count));
        std::memcpy(&address, bank.data() + 0xF08, sizeof(address));
        std::memcpy(&ring, bank.data() + 0xF10, sizeof(ring));
        CHECK(count == 0);
        CHECK(address == 0);
        CHECK(ring == 0);
        CHECK(zero_except_header());
    }
    SECTION("raw global and mirror tables preserve both bindless pool bases") {
        std::array<u8, 0x1000> bank{};
        constexpr u32 texture_base = 0x380;
        constexpr u32 sampler_base = 0x60;
        std::memcpy(bank.data() + Shader::BINDLESS_DRIVER_TEXTURE_BASE, &texture_base, sizeof(u32));
        std::memcpy(bank.data() + Shader::BINDLESS_DRIVER_SAMPLER_BASE, &sampler_base, sizeof(u32));
        Vulkan::Nvn::RawTableBuffer table;
        table.count = 7;
        table.address = 0x1234'5678'9ABC'DEF0;
        Vulkan::Nvn::RawTableBuffer mirrors;
        mirrors.count = 3;
        mirrors.address = 0x0BAD'F00D'0000'1000;
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0xFEDC'BA98'7654'3210, bank,
                                         {&mirrors, 0x5000'0000, 0x5003'0000});
        const auto word = [&](u32 offset) {
            u32 value;
            std::memcpy(&value, bank.data() + offset, sizeof(value));
            return value;
        };
        CHECK(word(Shader::Profile::RAW_GLOBAL_TABLE_OFFSET) == table.count);
        CHECK(word(Shader::BINDLESS_DRIVER_TEXTURE_BASE) == texture_base);
        CHECK(word(Shader::BINDLESS_DRIVER_SAMPLER_BASE) == sampler_base);
        Vulkan::Nvn::WriteRawGlobalTable(nullptr, 0, bank);
        CHECK(word(Shader::Profile::RAW_GLOBAL_TABLE_OFFSET) == 0);
        CHECK(word(Shader::BINDLESS_DRIVER_TEXTURE_BASE) == texture_base);
        CHECK(word(Shader::BINDLESS_DRIVER_SAMPLER_BASE) == sampler_base);
    }
    SECTION("the read-only mirror table follows the ring: count 0xf18, address 0xf20, bounds "
            "0xf28/0xf30") {
        static_assert(Shader::Profile::RAW_GLOBAL_ALIAS_COUNT_OFFSET == 0xF18);
        static_assert(Shader::Profile::RAW_GLOBAL_ALIAS_ADDRESS_OFFSET == 0xF20);
        static_assert(Shader::Profile::RAW_GLOBAL_ALIAS_LOW_OFFSET == 0xF28);
        static_assert(Shader::Profile::RAW_GLOBAL_ALIAS_HIGH_OFFSET == 0xF30);
        Vulkan::Nvn::RawTableBuffer table;
        table.count = 7;
        table.address = 0x1234'5678'9ABC'DEF0;
        Vulkan::Nvn::RawTableBuffer mirrors;
        mirrors.count = 3;
        mirrors.address = 0x0BAD'F00D'0000'1000;
        std::array<u8, 0x1000> bank{};
        std::memset(bank.data() + 0xF18, 0xCD, 0x20);
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0, bank,
                                         {&mirrors, 0x5000'0000, 0x5003'0000});
        const auto u64_at = [&](u32 offset) {
            u64 value = 0;
            std::memcpy(&value, bank.data() + offset, sizeof(value));
            return value;
        };
        CHECK(u64_at(0xF18) == 3);
        CHECK(u64_at(0xF20) == 0x0BAD'F00D'0000'1000);
        CHECK(u64_at(0xF28) == 0x5000'0000);
        CHECK(u64_at(0xF30) == 0x5003'0000);
        CHECK(std::all_of(bank.begin() + 0xF38, bank.end(), [](u8 b) { return b == 0; }));
        Vulkan::Nvn::RawTableBuffer empty;
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0, bank, {&empty, 0x5000'0000, 0x5003'0000});
        CHECK(std::all_of(bank.begin() + 0xF18, bank.end(), [](u8 b) { return b == 0; }));
        std::memset(bank.data() + 0xF18, 0xCD, 0x20);
        Vulkan::Nvn::WriteRawGlobalTable(&table, 0, bank);
        CHECK(std::all_of(bank.begin() + 0xF18, bank.end(), [](u8 b) { return b == 0; }));
    }
}

TEST_CASE("NVN raw coverage: a missed address is classified against the pools",
          "[nvn][raw_global][raw_coverage]") {
    using Vulkan::Nvn::ClassifyHleRawMiss;
    using Vulkan::Nvn::Pool;
    using VideoCommon::RawMissClass;
    std::map<u64, std::shared_ptr<Pool>> by_address;
    std::unordered_map<u64, std::shared_ptr<Pool>> by_serial;
    const auto add = [&](u64 serial, u64 address, u64 size, Pool::Backing backing) {
        auto pool = std::make_shared<Pool>();
        pool->serial = serial;
        pool->address = address;
        pool->size = size;
        pool->backing = backing;
        by_address[address] = pool;
        by_serial[serial] = pool;
        return pool;
    };
    add(1, 0x10000, 0x8000, Pool::Backing::Imported);
    add(2, 0x1000000, 0x4000, Pool::Backing::Mirror);
    add(3, 0x2000000, 0x4000, Pool::Backing::Imported)->pending = true;
    add(4, 0x3000000, 0x2000, Pool::Backing::DeviceLocal);
    const auto virtual_pool = add(5, 0x4000000, 0x40000, Pool::Backing::Virtual);
    virtual_pool->virtual_runs[0x0] = {.size = 0x1000, .physical_serial = 2, .physical_offset = 0};
    virtual_pool->virtual_runs[0x2000] = {.size = 0x1000, .physical_serial = 4,
                                          .physical_offset = 0};
    virtual_pool->virtual_runs[0x20000] = {.size = 0x1000, .physical_serial = 99,
                                           .physical_offset = 0};
    const std::vector<VideoCommon::RawGlobalRange> table{{0x10000, 0x7000'0000, 0x4000},
                                                         {0x4002000, 0x7100'0000, 0x1000}};
    const auto classify = [&](u64 guest) {
        return ClassifyHleRawMiss(guest, table, by_address, by_serial);
    };
    const auto text = [&](u64 guest) { return VideoCommon::RawMissKindText(classify(guest)); };

    CHECK(classify(0x10).kind == RawMissClass::Null);
    CHECK(classify(0x10010).kind == RawMissClass::Late);
    CHECK(classify(0x4002010).kind == RawMissClass::Late);
    CHECK(text(0x14010) == "past-end(+0x10 of 0x10000+0x4000)");
    CHECK(classify(0x900000).kind == RawMissClass::Unmapped);
    CHECK(text(0x1000010) == "mapped-gap(mirror pool 0x1000000+0x4000)");
    CHECK(text(0x2000010) == "mapped-gap(pending pool 0x2000000+0x4000)");
    CHECK(text(0x3000010) == "mapped-gap(device-local pool 0x3000000+0x2000)");
    CHECK(text(0x4000010) == "mapped-gap(virtual->mirror pool 0x4000000+0x40000)");
    CHECK(classify(0x4001010).kind == RawMissClass::Unmapped);
    CHECK(text(0x4020010) == "mapped-gap(virtual->destroyed pool 0x4000000+0x40000)");
}

TEST_CASE("Raw global lookup: a remembered range gives the address of a full search",
          "[nvn][raw_global]") {
    using VideoCommon::RawGlobalRange;
    std::mt19937_64 random{0x52415747};
    for (u32 round = 0; round < 64; ++round) {
        std::vector<RawGlobalRange> table;
        u64 guest = 0x1000 * (1 + random() % 16);
        const u32 count = round == 0 ? 0 : 1 + static_cast<u32>(random() % 300);
        for (u32 i = 0; i < count; ++i) {
            const u64 size = 0x1000 * (1 + random() % 32);
            table.push_back({guest, 0x7000'0000'0000 + (random() % 0x100000) * 0x1000, size});
            guest += size + (random() % 3 == 0 ? 0x1000 * (random() % 64) : 0);
        }
        VideoCommon::RawGlobalLastHit last{};
        const auto check = [&](u64 address) {
            const u64 expected = VideoCommon::TranslateRawGlobalAddress(table, address);
            REQUIRE(VideoCommon::TranslateRawGlobalAddressLastHit(table, address, last) ==
                    expected);
        };
        check(0);
        check(~u64{0});
        for (u32 i = 0; i < 2000; ++i) {
            if (table.empty() || random() % 8 == 0) {
                check(random() % (guest + 0x10000));
                continue;
            }
            const RawGlobalRange& range = table[random() % table.size()];
            check(range.guest);
            check(range.guest + range.size - 1);
            check(range.guest + range.size);
            check(range.guest - 1);
            check(range.guest + random() % range.size);
        }
    }
}
