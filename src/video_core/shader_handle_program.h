// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/memory_manager.h"

namespace VideoCommon {


template <typename Memory, typename CbufAddress>
GPUVAddr StorageBufferBase(const Shader::Info& info, u32 binding, Memory& gpu_memory,
                           CbufAddress& cbuf_address, u64 storage_alignment) {
    if (binding >= info.storage_buffers_descriptors.size()) {
        return 0;
    }
    const auto& descriptor{info.storage_buffers_descriptors[binding]};
    const GPUVAddr cbuf{cbuf_address(descriptor.cbuf_index)};
    if (cbuf == 0) {
        return 0;
    }
    GPUVAddr base{gpu_memory.template Read<u64>(cbuf + descriptor.cbuf_offset)};
    if (base != 0 && descriptor.indirect_offset != ~0U) {
        base = gpu_memory.template Read<u64>(base + descriptor.indirect_offset);
    }
    return base & ~(GPUVAddr{(std::max)(storage_alignment, u64{1})} - 1);
}

template <typename Memory, typename CbufAddress>
u32 EvaluateTextureHandle(const Shader::Info& info, u32 program, Memory& gpu_memory,
                          CbufAddress&& cbuf_address, u64 storage_alignment, u32 element = 0) {
    return Shader::EvaluateHandleProgram(
               info.handle_programs[program],
               [&](u32 index, u32 offset) -> u32 {
                   const GPUVAddr base{cbuf_address(index)};
                   return base != 0 ? gpu_memory.template Read<u32>(base + offset) : 0U;
               },
               [&](u32 binding, u32 offset) -> u32 {
                   const GPUVAddr base{StorageBufferBase(info, binding, gpu_memory, cbuf_address,
                                                         storage_alignment)};
                   return base != 0 ? gpu_memory.template Read<u32>(base + offset) : 0U;
               },
               element)
        .value_or(0U);
}

template <typename Memory, typename CbufAddress, typename Output>
void EvaluateTextureHandles(const Shader::Info& info, u32 program, Memory& gpu_memory,
                            CbufAddress&& cbuf_address, u64 storage_alignment, u32 count,
                            Output&& output) {
    struct CbufWord {
        u32 index;
        u32 offset;
        u32 value;
    };
    std::array<CbufWord, 16> words;
    size_t num_words{};
    std::array<GPUVAddr, Shader::Info::MAX_SSBOS> bases;
    u64 known_bases{};
    const auto read_cbuf = [&](u32 index, u32 offset) -> u32 {
        for (size_t word = 0; word < num_words; ++word) {
            if (words[word].index == index && words[word].offset == offset) {
                return words[word].value;
            }
        }
        const GPUVAddr base{cbuf_address(index)};
        const u32 value{base != 0 ? gpu_memory.template Read<u32>(base + offset) : 0U};
        if (num_words < words.size()) {
            words[num_words++] = {index, offset, value};
        }
        return value;
    };
    const auto read_storage = [&](u32 binding, u32 offset) -> u32 {
        if (binding >= bases.size()) {
            return 0U;
        }
        if ((known_bases & (u64{1} << binding)) == 0) {
            bases[binding] =
                StorageBufferBase(info, binding, gpu_memory, cbuf_address, storage_alignment);
            known_bases |= u64{1} << binding;
        }
        return bases[binding] != 0 ? gpu_memory.template Read<u32>(bases[binding] + offset) : 0U;
    };
    for (u32 element = 0; element < count; ++element) {
        output(element, Shader::EvaluateHandleProgram(info.handle_programs[program], read_cbuf,
                                                      read_storage, element)
                            .value_or(0U));
    }
}

struct HandleProgramSnapshot {
    struct CbufInput {
        u32 index;
        GPUVAddr address;
    };
    struct MemoryInput {
        GPUVAddr address;
        const u8* pointer;
        u64 value;
        u8 size;
    };
    std::vector<CbufInput> cbufs;
    std::vector<MemoryInput> memory;
    u32 value{};
    bool valid{};
};

template <typename Memory>
[[nodiscard]] const u8* HandleProgramHostPointer(Memory& memory, GPUVAddr address,
                                                 size_t size) noexcept {
    if constexpr (requires { memory.GetPointer(address); }) {
        constexpr GPUVAddr PageSize = 0x1000;
        const GPUVAddr offset = address & (PageSize - 1);
        if (offset + size <= PageSize) {
            return static_cast<const u8*>(memory.GetPointer(address));
        }
    }
    return nullptr;
}

namespace handle_program_detail {

template <typename Memory>
struct HandleProgramRecordingMemory {
    Memory& memory;
    std::vector<HandleProgramSnapshot::MemoryInput>& memory_inputs;

    template <typename T>
    T Read(GPUVAddr address) const {
        const T value = memory.template Read<T>(address);
        memory_inputs.push_back({
            .address = address,
            .pointer = HandleProgramHostPointer(memory, address, sizeof(T)),
            .value = static_cast<u64>(value),
            .size = static_cast<u8>(sizeof(T)),
        });
        return value;
    }
};

}

template <typename Memory, typename CbufAddress>
[[nodiscard]] HandleProgramSnapshot RecordHandleProgram(const Shader::Info& info, u32 program,
                                                        Memory& memory, CbufAddress&& cbuf_address,
                                                        u64 storage_alignment, u32 element = 0) {
    HandleProgramSnapshot snapshot;
    handle_program_detail::HandleProgramRecordingMemory<Memory> recording{memory,
                                                                          snapshot.memory};
    snapshot.value = EvaluateTextureHandle(
        info, program, recording,
        [&](u32 index) -> GPUVAddr {
            const GPUVAddr address = cbuf_address(index);
            snapshot.cbufs.push_back({index, address});
            return address;
        },
        storage_alignment, element);
    snapshot.valid = true;
    return snapshot;
}

template <typename Memory, typename CbufAddress>
[[nodiscard]] bool HandleProgramSnapshotMatches(const HandleProgramSnapshot& snapshot,
                                                Memory& memory, CbufAddress&& cbuf_address) {
    if (!snapshot.valid) {
        return false;
    }
    for (const auto& cbuf : snapshot.cbufs) {
        if (cbuf_address(cbuf.index) != cbuf.address) {
            return false;
        }
    }
    for (const auto& input : snapshot.memory) {
        u64 value{};
        if (input.pointer != nullptr) {
            if (input.size == sizeof(u32)) {
                u32 word{};
                std::memcpy(&word, input.pointer, sizeof(word));
                value = word;
            } else {
                std::memcpy(&value, input.pointer, sizeof(value));
            }
        } else if (input.size == sizeof(u32)) {
            value = memory.template Read<u32>(input.address);
        } else {
            value = memory.template Read<u64>(input.address);
        }
        if (value != input.value) {
            return false;
        }
    }
    return true;
}

class TextureHandleCache {
public:
    static bool Enabled() {
        static constexpr bool enabled = true;
        return enabled;
    }

    template <typename Memory, typename CbufAddress>
    u32 Evaluate(const Shader::Info& info, u32 program, Memory& memory,
                 CbufAddress&& cbuf_address, u64 storage_alignment, u32 element = 0) {
        if (!Enabled()) {
            return EvaluateTextureHandle(info, program, memory, cbuf_address, storage_alignment,
                                         element);
        }
        bool unchanged = valid && last_info == &info && last_program == program &&
                         last_alignment == storage_alignment && last_element == element;
        if (unchanged) {
            for (const auto& input : cbuf_inputs) {
                if (cbuf_address(input.index) != input.address) {
                    unchanged = false;
                    break;
                }
            }
        }
        if (unchanged) {
            for (const auto& input : memory_inputs) {
                const u64 value = input.size == sizeof(u32)
                                      ? memory.template Read<u32>(input.address)
                                      : memory.template Read<u64>(input.address);
                if (value != input.value) {
                    unchanged = false;
                    break;
                }
            }
        }
        if (unchanged) {
            return result;
        }
        valid = false;
        cbuf_inputs.clear();
        memory_inputs.clear();
        RecordingMemory<Memory> recording{memory, memory_inputs};
        result = EvaluateTextureHandle(
            info, program, recording,
            [&](u32 index) -> GPUVAddr {
                const GPUVAddr address = cbuf_address(index);
                cbuf_inputs.push_back({index, address});
                return address;
            },
            storage_alignment, element);
        last_info = &info;
        last_program = program;
        last_alignment = storage_alignment;
        last_element = element;
        valid = true;
        return result;
    }

private:
    struct CbufInput {
        u32 index;
        GPUVAddr address;
    };
    struct MemoryInput {
        GPUVAddr address;
        u64 value;
        size_t size;
    };
    template <typename Memory>
    struct RecordingMemory {
        Memory& memory;
        std::vector<MemoryInput>& inputs;

        template <typename T>
        T Read(GPUVAddr address) const {
            const T value = memory.template Read<T>(address);
            inputs.push_back({address, value, sizeof(T)});
            return value;
        }
    };
    std::vector<CbufInput> cbuf_inputs;
    std::vector<MemoryInput> memory_inputs;
    const Shader::Info* last_info{};
    u64 last_alignment{};
    u32 last_program{};
    u32 last_element{};
    u32 result{};
    bool valid{};
};

}
