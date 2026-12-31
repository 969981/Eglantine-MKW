// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>

#include "common/common_types.h"
#include "core/arm/scarletnx/scarletnx_x64_store.h"

namespace Core::ScarletNxX64 {

struct Atomic {
    enum class Operation {
        CompareExchange,
        CompareExchangePair,
        Exchange,
        ExchangeAdd,
    };

    u64 address{};
    std::size_t size{};
    std::size_t length{};
    Operation operation{Operation::CompareExchange};
    unsigned index{};
};

using AtomicValue = std::array<u64, 2>;

inline bool DecodeAtomic(const u8* code, const std::array<u64, 16>& regs, u64 arena,
                         u64 fault_address, std::size_t page_size, Atomic& result) {
    if (code == nullptr || page_size == 0) {
        return false;
    }
    std::size_t pos = 0;
    bool lock = false;
    bool operand_size = false;
    for (unsigned prefixes = 0; prefixes < 2; ++prefixes) {
        if (code[pos] == 0xf0 && !lock) {
            lock = true;
            ++pos;
        } else if (code[pos] == 0x66 && !operand_size) {
            operand_size = true;
            ++pos;
        } else {
            break;
        }
    }
    const u8 rex = (code[pos] & 0xf0) == 0x40 ? code[pos++] : 0;
    const bool wide = (rex & 8) != 0;
    u8 op = code[pos++];
    Atomic atomic;
    if (op == 0x86 || op == 0x87) {
        atomic.operation = Atomic::Operation::Exchange;
    } else if (op == 0x0f && lock) {
        op = code[pos++];
        if (op == 0xb0 || op == 0xb1) {
            atomic.operation = Atomic::Operation::CompareExchange;
        } else if (op == 0xc0 || op == 0xc1) {
            atomic.operation = Atomic::Operation::ExchangeAdd;
        } else if (op == 0xc7 && wide) {
            atomic.operation = Atomic::Operation::CompareExchangePair;
        } else {
            return false;
        }
    } else {
        return false;
    }
    const bool pair = atomic.operation == Atomic::Operation::CompareExchangePair;
    atomic.size = pair ? 16 : (op & 1) == 0 ? 1 : wide ? 8 : operand_size ? 2 : 4;
    if (!DecodeMemoryOperand(code, pos, rex, regs, atomic.address, atomic.index)) {
        return false;
    }
    if ((pair && (atomic.index & 7) != 1) || (atomic.size == 1 && rex == 0 && atomic.index >= 4)) {
        return false;
    }
    atomic.address -= arena;
    if (atomic.address != fault_address ||
        atomic.size > page_size - atomic.address % page_size) {
        return false;
    }
    atomic.length = pos;
    result = atomic;
    return true;
}

template <typename Load, typename Swap>
bool CompleteAtomic(const Atomic& atomic, std::array<u64, 16>& regs, u64& flags, Load load,
                    Swap swap) {
    constexpr unsigned Rax = 0;
    constexpr unsigned Rcx = 1;
    constexpr unsigned Rdx = 2;
    constexpr unsigned Rbx = 3;
    constexpr u64 Carry = 1u << 0;
    constexpr u64 Parity = 1u << 2;
    constexpr u64 Adjust = 1u << 4;
    constexpr u64 Zero = 1u << 6;
    constexpr u64 Sign = 1u << 7;
    constexpr u64 Overflow = 1u << 11;

    const bool pair = atomic.operation == Atomic::Operation::CompareExchangePair;
    const u64 mask = atomic.size >= 8 ? ~u64{0} : (u64{1} << (atomic.size * 8)) - 1;
    const u64 top = mask ^ (mask >> 1);
    const auto assign = [&](unsigned reg, u64 value) {
        regs[reg] = atomic.size >= 4 ? value : (regs[reg] & ~mask) | value;
    };
    const auto set_flags = [&](u64 left, u64 right, u64 value, bool carry, u64 overflow) {
        flags &= ~(Carry | Parity | Adjust | Zero | Sign | Overflow);
        flags |= (carry ? Carry : 0) | (value == 0 ? Zero : 0) | ((value & top) != 0 ? Sign : 0) |
                 ((overflow & top) != 0 ? Overflow : 0) | ((left ^ right ^ value) & Adjust) |
                 (std::popcount(value & 0xff) % 2 == 0 ? Parity : 0);
    };

    while (true) {
        AtomicValue current{};
        if (!load(current)) {
            return false;
        }
        if (pair) {
            const AtomicValue expected{regs[Rax], regs[Rdx]};
            const bool equal = current == expected;
            if (!swap(equal ? AtomicValue{regs[Rbx], regs[Rcx]} : current, current)) {
                continue;
            }
            regs[Rax] = current[0];
            regs[Rdx] = current[1];
            flags = equal ? flags | Zero : flags & ~Zero;
            return true;
        }
        const u64 old = current[0];
        const u64 source = regs[atomic.index] & mask;
        if (atomic.operation == Atomic::Operation::CompareExchange) {
            const u64 expected = regs[Rax] & mask;
            if (old == expected) {
                if (!swap(AtomicValue{source}, current)) {
                    continue;
                }
            } else {
                assign(Rax, old);
            }
            const u64 value = (expected - old) & mask;
            set_flags(expected, old, value, expected < old, (expected ^ old) & (expected ^ value));
            return true;
        }
        const bool add = atomic.operation == Atomic::Operation::ExchangeAdd;
        const u64 value = add ? (old + source) & mask : source;
        if (!swap(AtomicValue{value}, current)) {
            continue;
        }
        assign(atomic.index, old);
        if (add) {
            set_flags(old, source, value, value < old, ~(old ^ source) & (old ^ value));
        }
        return true;
    }
}

template <typename Memory>
bool CompleteAtomicInMemory(const Atomic& atomic, std::array<u64, 16>& regs, u64& flags,
                            Memory& memory) {
    const u64 address = atomic.address;
    return CompleteAtomic(
        atomic, regs, flags,
        [&](AtomicValue& value) {
            switch (atomic.size) {
            case 1:
                value[0] = memory.Read8(address);
                return true;
            case 2:
                value[0] = memory.Read16(address);
                return true;
            case 4:
                value[0] = memory.Read32(address);
                return true;
            case 8:
                value[0] = memory.Read64(address);
                return true;
            default:
                return memory.ReadBlock(address, value.data(), sizeof(value));
            }
        },
        [&](const AtomicValue& data, const AtomicValue& expected) {
            switch (atomic.size) {
            case 1:
                return memory.WriteExclusive8(address, static_cast<u8>(data[0]),
                                              static_cast<u8>(expected[0]));
            case 2:
                return memory.WriteExclusive16(address, static_cast<u16>(data[0]),
                                               static_cast<u16>(expected[0]));
            case 4:
                return memory.WriteExclusive32(address, static_cast<u32>(data[0]),
                                               static_cast<u32>(expected[0]));
            case 8:
                return memory.WriteExclusive64(address, data[0], expected[0]);
            default:
                return memory.WriteExclusive128(address, u128{data[0], data[1]},
                                                u128{expected[0], expected[1]});
            }
        });
}

}
