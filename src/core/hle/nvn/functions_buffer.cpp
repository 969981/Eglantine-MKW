// SPDX-FileCopyrightText: Copyright (c) 2026 seedds (nxnative)
// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later AND MIT

#include <algorithm>
#include <array>
#include <atomic>
#include <string>

#include <fmt/format.h>

#include "common/boot_counter.h"
#include "common/logging.h"
#include "core/hle/nvn/hle_call.h"
#include "core/hle/nvn/hle_runtime.h"
#include "core/hle/nvn/thunk_encoding.h"

namespace Core::NvnHle::Hle {

bool FindMemoryPoolBySerial(u64 serial, u64& pool_va, u32& flags);

namespace {

constexpr u64 BbDevice = 0x00;
constexpr u64 BbPool = 0x08;
constexpr u64 BbOffset = 0x10;
constexpr u64 BbSize = 0x18;
constexpr u64 BbBytes = 0x20;

using Thunk::StoreField;
constexpr auto BufferDefaultsCode = Thunk::LeafWords(
    StoreField<u64, BbPool, 31>, StoreField<u64, BbOffset, 31>, StoreField<u64, BbSize, 31>);
constexpr auto BufferDeviceCode = Thunk::LeafWords(StoreField<u64, BbDevice>);
constexpr auto BufferStorageCode = Thunk::LeafWords(
    StoreField<u64, BbPool>, StoreField<u64, BbOffset, 2>, StoreField<u64, BbSize, 3>);

constexpr u32 PoolCpuNoAccess = 0x1;
constexpr u32 PoolPhysical = 0x100;
constexpr u32 PoolVirtual = 0x200;

constexpr u64 BufferObjectBytes = 0x30;

constexpr u32 LoggedCallers = 8;

std::string DescribeCallers(Call& c) {
    std::string callers = fmt::format("{:#x}", c.ctx.lr);
    u64 frame = c.ctx.fp;
    for (u32 i = 0; i < LoggedCallers && frame != 0 && frame % 16 == 0; ++i) {
        callers += fmt::format(" {:#x}", c.Load<u64>(frame + 8));
        const u64 next = c.Load<u64>(frame);
        if (next <= frame) {
            break;
        }
        frame = next;
    }
    return callers;
}

void nvnBufferBuilderSetDefaults(Call& c) {
    const u64 builder = c.args.NextPointer();
    const u64 device = c.Load<u64>(builder + BbDevice);
    c.Zero(builder, BbBytes);
    c.Store<u64>(builder + BbDevice, device);
}

void nvnBufferBuilderSetDevice(Call& c) {
    const u64 builder = c.args.NextPointer();
    c.Store<u64>(builder + BbDevice, c.args.NextPointer());
}

void nvnBufferBuilderSetStorage(Call& c) {
    const u64 builder = c.args.NextPointer();
    const u64 pool = c.args.NextPointer();
    const s64 offset = c.args.NextS64();
    const u64 size = c.args.NextU64();
    c.Store<u64>(builder + BbPool, pool);
    c.Store<s64>(builder + BbOffset, offset);
    c.Store<u64>(builder + BbSize, size);
}

void nvnBufferBuilderGetDevice(Call& c) {
    c.ret.SetU64(c.Load<u64>(c.args.NextPointer() + BbDevice));
}

void nvnBufferBuilderGetMemoryPool(Call& c) {
    c.ret.SetU64(c.Load<u64>(c.args.NextPointer() + BbPool));
}

void nvnBufferBuilderGetMemoryOffset(Call& c) {
    c.ret.SetU64(c.Load<u64>(c.args.NextPointer() + BbOffset));
}

void nvnBufferBuilderGetSize(Call& c) {
    c.ret.SetU64(c.Load<u64>(c.args.NextPointer() + BbSize));
}

void nvnBufferInitialize(Call& c) {
    const u64 buffer = c.args.NextPointer();
    const u64 builder = c.args.NextPointer();
    const u64 pool = c.Load<u64>(builder + BbPool);
    const u64 offset = c.Load<u64>(builder + BbOffset);
    const u64 size = c.Load<u64>(builder + BbSize);
    const auto pool_info = c.rec.GetMemoryPool(pool);
    if (pool_info && (pool_info->flags & PoolPhysical) != 0) {
        c.Zero(buffer, BufferObjectBytes);
        c.ret.SetBool(false);
        return;
    }
    if (!pool_info) {
        c.Zero(buffer, BufferObjectBytes);
    }
    if (!pool_info || !c.rec.BufferInitialize(buffer, pool, offset, size)) {
        static Common::BootCounter logged;
        if (logged.First()) {
            LOG_WARNING(Core,
                        "[nvn] BufferInitialize failed (pool {:#x} offset {:#x} size {:#x}): the "
                        "pool is not an initialized memory pool, called from {}",
                        pool, offset, size, DescribeCallers(c));
        }
        c.ret.SetBool(false);
        return;
    }
    const u32 pool_offset = c.runtime.device.buffer_pool_offset.load(std::memory_order_relaxed);
    if (pool_offset != 0) {
        c.Store<u64>(buffer + pool_offset, pool);
    }
    c.ret.SetBool(true);
}

void nvnBufferFinalize(Call& c) {
    c.rec.BufferFinalize(c.args.NextPointer());
}

void nvnBufferSetDebugLabel(Call& c) {
    static_cast<void>(c);
}

template <bool Map>
bool TryBufferAddress(VideoCommon::Nvn::Recorder& rec, u64& x0, const std::array<u64, 6>&) {
    const auto info = rec.TryGetBuffer(x0);
    if (!info) {
        return false;
    }
    x0 = Map && (info->pool_flags & (PoolCpuNoAccess | PoolVirtual)) != 0 ? 0 : info->address;
    return true;
}

void nvnBufferGetAddress(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    c.ret.SetU64(info ? info->address : 0);
}

void nvnBufferMap(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    if (!info || (info->pool_flags & (PoolCpuNoAccess | PoolVirtual)) != 0) {
        c.ret.SetU64(0);
        return;
    }
    c.ret.SetU64(info->address);
}

void nvnBufferFlushMappedRange(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    const s64 offset = c.args.NextS64();
    const u64 size = c.args.NextU64();
    if (info && offset >= 0 && static_cast<u64>(offset) < info->size) {
        NoteMappedRangeWritten(c, info->address + static_cast<u64>(offset),
                               (std::min)(size, info->size - static_cast<u64>(offset)));
    }
}

void nvnBufferInvalidateMappedRange(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    const s64 offset = c.args.NextS64();
    const u64 size = c.args.NextU64();
    if (info && offset >= 0 && static_cast<u64>(offset) < info->size) {
        InvalidateMappedRange(c, info->address + static_cast<u64>(offset),
                              (std::min)(size, info->size - static_cast<u64>(offset)));
    }
}

void nvnBufferGetMemoryPool(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    u64 pool_va = 0;
    u32 flags = 0;
    if (info && FindMemoryPoolBySerial(info->pool_serial, pool_va, flags)) {
        c.ret.SetU64(pool_va);
        return;
    }
    c.ret.SetU64(0);
}

void nvnBufferGetMemoryOffset(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    c.ret.SetU64(info ? info->offset : 0);
}

void nvnBufferGetSize(Call& c) {
    const auto info = c.rec.GetBuffer(c.args.NextPointer());
    c.ret.SetU64(info ? info->size : 0);
}

void nvnBufferGetDebugID(Call& c) {
    c.ret.SetU64(0);
}

template <u64 Offset>
bool TryBufferBuilderGet(VideoCommon::Nvn::Recorder& rec, u64& x0,
                         const std::array<u64, 6>&) {
    u64 value = 0;
    rec.ScalarReadGuest(x0 + Offset, &value, sizeof(value));
    x0 = value;
    return true;
}

bool TryBufferInitialize(VideoCommon::Nvn::Recorder& rec, u64& x0,
                         const std::array<u64, 6>& args) {
    const u64 buffer = x0;
    const u64 builder = args[0];
    u64 pool = 0;
    u64 offset = 0;
    u64 size = 0;
    rec.ScalarReadGuest(builder + BbPool, &pool, sizeof(pool));
    rec.ScalarReadGuest(builder + BbOffset, &offset, sizeof(offset));
    rec.ScalarReadGuest(builder + BbSize, &size, sizeof(size));
    const auto pool_info = rec.GetMemoryPool(pool);
    const std::array<u8, BufferObjectBytes> zeros{};
    if (pool_info && (pool_info->flags & PoolPhysical) != 0) {
        rec.ScalarWriteGuest(buffer, zeros.data(), zeros.size());
        x0 = 0;
        return true;
    }
    if (!pool_info) {
        rec.ScalarWriteGuest(buffer, zeros.data(), zeros.size());
    }
    if (!pool_info || !rec.BufferInitialize(buffer, pool, offset, size)) {
        x0 = 0;
        return true;
    }
    const u32 pool_offset = Runtime::Instance().device.buffer_pool_offset.load(
        std::memory_order_relaxed);
    if (pool_offset != 0) {
        rec.ScalarWriteGuest(buffer + pool_offset, &pool, sizeof(pool));
    }
    x0 = 1;
    return true;
}

bool TryBufferFinalize(VideoCommon::Nvn::Recorder& rec, u64& x0,
                       const std::array<u64, 6>&) {
    rec.BufferFinalize(x0);
    return true;
}

bool TryBufferGetMemoryPool(VideoCommon::Nvn::Recorder& rec, u64& x0,
                            const std::array<u64, 6>&) {
    const auto info = rec.GetBuffer(x0);
    u64 pool_va = 0;
    u32 flags = 0;
    x0 = info && FindMemoryPoolBySerial(info->pool_serial, pool_va, flags) ? pool_va : 0;
    return true;
}

bool TryBufferGetMemoryOffset(VideoCommon::Nvn::Recorder& rec, u64& x0,
                              const std::array<u64, 6>&) {
    const auto info = rec.GetBuffer(x0);
    x0 = info ? info->offset : 0;
    return true;
}

bool TryBufferGetSize(VideoCommon::Nvn::Recorder& rec, u64& x0, const std::array<u64, 6>&) {
    const auto info = rec.GetBuffer(x0);
    x0 = info ? info->size : 0;
    return true;
}

bool TryBufferGetDebugID(VideoCommon::Nvn::Recorder&, u64& x0, const std::array<u64, 6>&) {
    x0 = 0;
    return true;
}

}

void RegisterBufferFunctions(Registry& registry) {
    registry.AddGuest<&nvnBufferBuilderSetDefaults, BufferDefaultsCode>(
        "nvnBufferBuilderSetDefaults");
    registry.AddGuest<&nvnBufferBuilderSetDevice, BufferDeviceCode>("nvnBufferBuilderSetDevice");
    registry.AddGuest<&nvnBufferBuilderSetStorage, BufferStorageCode>("nvnBufferBuilderSetStorage");
    registry.Add<&nvnBufferBuilderGetDevice>("nvnBufferBuilderGetDevice",
                                             &TryBufferBuilderGet<BbDevice>);
    registry.Add<&nvnBufferBuilderGetMemoryPool>("nvnBufferBuilderGetMemoryPool",
                                                 &TryBufferBuilderGet<BbPool>);
    registry.Add<&nvnBufferBuilderGetMemoryOffset>("nvnBufferBuilderGetMemoryOffset",
                                                   &TryBufferBuilderGet<BbOffset>);
    registry.Add<&nvnBufferBuilderGetSize>("nvnBufferBuilderGetSize",
                                           &TryBufferBuilderGet<BbSize>);
    registry.Add<&nvnBufferInitialize>("nvnBufferInitialize", &TryBufferInitialize);
    registry.Add<&nvnBufferFinalize>("nvnBufferFinalize", &TryBufferFinalize);
    NVN_HLE(registry, nvnBufferSetDebugLabel);
    registry.Add<&nvnBufferGetAddress>("nvnBufferGetAddress", &TryBufferAddress<false>);
    registry.Add<&nvnBufferMap>("nvnBufferMap", &TryBufferAddress<true>);
    registry.Add<&nvnBufferGetMemoryPool>("nvnBufferGetMemoryPool", &TryBufferGetMemoryPool);
    registry.Add<&nvnBufferGetMemoryOffset>("nvnBufferGetMemoryOffset",
                                            &TryBufferGetMemoryOffset);
    registry.Add<&nvnBufferGetSize>("nvnBufferGetSize", &TryBufferGetSize);
    registry.Add<&nvnBufferGetDebugID>("nvnBufferGetDebugID", &TryBufferGetDebugID);
    NVN_HLE(registry, nvnBufferFlushMappedRange);
    NVN_HLE(registry, nvnBufferInvalidateMappedRange);
}

}
