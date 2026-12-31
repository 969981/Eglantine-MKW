// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Adapted from https://github.com/zortos293/Lichii/pull/3798

#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/sparse_large_vector.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

constexpr u64 RIG_BASE = 0x40000000;
constexpr u64 PAGE = Core::Memory::YUZU_PAGESIZE;
constexpr u64 HOST_BACKING_OFFSET = 0x30000;
constexpr u64 HOST_PAGE = 0x1000;

bool IsHostReadable(const u8* address) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(address, &info, sizeof(info)) == sizeof(info));
    return (info.Protect & 0xFF) != PAGE_NOACCESS;
#else
    int fds[2];
    REQUIRE(pipe(fds) == 0);
    const bool readable = write(fds[1], address, 1) == 1;
    close(fds[0]);
    close(fds[1]);
    return readable;
#endif
}

template <typename Body>
void WithFastmemMemory(size_t pages, Body&& body,
                       Settings::CpuBackend backend = Settings::CpuBackend::Dynarmic) {
    ScopedSystemTestContext environment;
    const bool previous_reactive = Settings::values.use_reactive_flushing.GetValue();
    const auto previous_backend = Settings::values.cpu_backend.GetValue();
    Settings::values.cpu_backend.SetValue(backend);
    Settings::values.use_reactive_flushing.SetValue(backend == Settings::CpuBackend::Dynarmic);
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(previous_reactive);
        Settings::values.cpu_backend.SetValue(previous_backend);
    };

    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    auto& page_table = process.GetPageTable();
    auto& memory = process.GetMemory();
    REQUIRE(page_table
                .Initialize(Kernel::Svc::CreateProcessFlag::AddressSpace64Bit, false, false, false,
                            Kernel::KMemoryManager::Pool::Application, 0x8000000, 0x1000,
                            &kernel.GetSystemSystemResource(), kernel.GetSystemResourceLimit(),
                            memory, 0)
                .IsSuccess());
    SCOPE_EXIT {
        page_table.Finalize();
    };
    Kernel::Svc::CreateProcessParameter parameters{};
    parameters.flags = Kernel::Svc::CreateProcessFlag::AddressSpace64Bit |
                       Kernel::Svc::CreateProcessFlag::IsApplication;
    REQUIRE(
        process.Initialize(kernel, parameters, kernel.GetSystemResourceLimit(), false).IsSuccess());
    SCOPE_EXIT {
        process.GetResourceLimit()->Close(kernel);
    };
    memory.SetCurrentPageTable(process);
    auto& table = page_table.GetImpl();
    REQUIRE(table.fastmem_arena != nullptr);
    const u64 size = pages * PAGE;
    memory.MapMemoryRegion(table, RIG_BASE, size, Core::DramMemoryMap::Base + HOST_BACKING_OFFSET,
                           Common::MemoryPermission::ReadWrite, false);
    SCOPE_EXIT {
        memory.UnmapRegion(table, RIG_BASE, size, false);
    };
    body(memory, table);
}

}

TEST_CASE("ScarletNX can write repeatedly uncached fastmem pages", "[core][memory][scarletnx]") {
    WithFastmemMemory(
        1,
        [](Core::Memory::Memory& memory, Common::PageTable& table) {
            u8* const page = table.fastmem_arena + RIG_BASE;
            const auto writable = [&] {
#ifdef _WIN32
                MEMORY_BASIC_INFORMATION info{};
                REQUIRE(VirtualQuery(page, &info, sizeof(info)) == sizeof(info));
                return (info.Protect & 0xFF) == PAGE_READWRITE;
#else
                int fds[2];
                REQUIRE(pipe(fds) == 0);
                SCOPE_EXIT {
                    close(fds[0]);
                    close(fds[1]);
                };
                REQUIRE(write(fds[1], "x", 1) == 1);
                return read(fds[0], page, 1) == 1;
#endif
            };
            for (int i = 0; i < 32; ++i) {
                memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, true);
                REQUIRE_FALSE(writable());
                memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, false);
                REQUIRE(writable());
            }
        },
        Settings::CpuBackend::ScarletNx);
}

TEST_CASE("Memory keeps protection of repeatedly cached pages", "[core][memory]") {
    if (Common::HostPage.size != PAGE) {
        SKIP("Needs host pages of the guest page size");
    }
    WithFastmemMemory(3, [](Core::Memory::Memory& memory, Common::PageTable& table) {
        const auto readable = [&](u64 page) {
            return IsHostReadable(table.fastmem_arena + RIG_BASE + page * PAGE);
        };

        memory.RasterizerMarkRegionCached(RIG_BASE, 3 * PAGE, true);
        REQUIRE_FALSE(readable(1));
        memory.RasterizerMarkRegionCached(RIG_BASE, 3 * PAGE, false);
        REQUIRE(readable(1));

        for (int i = 0; i < 32; ++i) {
            memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, true);
            memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, false);
        }
        REQUIRE_FALSE(readable(1));
        memory.RasterizerMarkRegionCached(RIG_BASE, 3 * PAGE, true);
        REQUIRE_FALSE(readable(0));
        REQUIRE_FALSE(readable(1));
        REQUIRE_FALSE(readable(2));
        memory.RasterizerMarkRegionCached(RIG_BASE, 3 * PAGE, false);
        REQUIRE(readable(0));
        REQUIRE_FALSE(readable(1));
        REQUIRE(readable(2));

        memory.Write32(RIG_BASE + PAGE, 0x12345678);
        REQUIRE(memory.Read32(RIG_BASE + PAGE) == 0x12345678);
        REQUIRE(table.entries[(RIG_BASE + PAGE) >> 12].Type() == Common::PageType::Memory);

        memory.ProtectRegion(table, RIG_BASE, 3 * PAGE, Common::MemoryPermission::ReadWrite);
        REQUIRE(readable(1));
        for (int i = 0; i < 32; ++i) {
            memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, true);
            memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, false);
        }
        REQUIRE_FALSE(readable(1));
        memory.UnmapRegion(table, RIG_BASE, 3 * PAGE, false);
        memory.MapMemoryRegion(table, RIG_BASE, 3 * PAGE,
                               Core::DramMemoryMap::Base + HOST_BACKING_OFFSET,
                               Common::MemoryPermission::ReadWrite, false);
        REQUIRE(readable(1));
        memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, true);
        REQUIRE_FALSE(readable(1));

        memory.MarkRegionDebug(RIG_BASE + PAGE, PAGE, true);
        memory.MarkRegionDebug(RIG_BASE + PAGE, PAGE, false);
        REQUIRE_FALSE(readable(1));
        memory.RasterizerMarkRegionCached(RIG_BASE + PAGE, PAGE, false);
        memory.MarkRegionDebug(RIG_BASE + PAGE, PAGE, true);
        REQUIRE_FALSE(readable(1));
        memory.MarkRegionDebug(RIG_BASE + PAGE, PAGE, false);
        REQUIRE(readable(1));
    });
}

TEST_CASE("Memory protects a cached page again after it was uncached twice", "[core][memory]") {
    WithFastmemMemory(1, [](Core::Memory::Memory& memory, Common::PageTable& table) {
        const u8* const page = table.fastmem_arena + RIG_BASE;

        memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, true);
        memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, false);
        for (int i = 0; i < 32; ++i) {
            memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, true);
            REQUIRE_FALSE(IsHostReadable(page));
            memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, false);
            memory.RasterizerMarkRegionCached(RIG_BASE, PAGE, false);
        }
    });
}
