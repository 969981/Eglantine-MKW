// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cstring>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/fence_manager.h"
#include "video_core/query_cache/query_cache.h"
#include "video_core/rasterizer_interface.h"

namespace {

class QueryRasterizer final : public VideoCore::RasterizerInterface {
public:
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&& operation, bool) override {
        ++fences;
        if (defer) {
            pending.push_back(std::move(operation));
        } else {
            operation();
        }
    }
    void SyncOperation(std::function<void()>&& operation) override {
        pending.push_back(std::move(operation));
    }
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

    bool defer{};
    u32 fences{};
    std::vector<std::function<void()>> pending;
};

struct FenceCache {
    std::mutex mutex;
    std::atomic<u32> committed{};
    std::atomic<u32> popped{};
    bool pending{};

    bool HasUncommittedFlushes() const {
        return pending;
    }
    bool HasAsyncFlushWork() const {
        return pending;
    }
    void CommitAsyncFlushes() {
        pending = false;
        ++committed;
    }
    bool CommitAsyncFlushesIfNeeded() {
        CommitAsyncFlushes();
        return true;
    }
    void PopAsyncFlushes() {
        ++popped;
    }
};

struct FenceTraits {
    using FenceType = std::shared_ptr<VideoCommon::FenceBase>;
    using TextureCacheType = FenceCache;
    using BufferCacheType = FenceCache;
    using QueryCacheType = FenceCache;
    static constexpr bool HAS_ASYNC_CHECK = true;
};

class TestFenceManager final : public VideoCommon::FenceManager<FenceTraits> {
public:
    using Fence = FenceTraits::FenceType;

    TestFenceManager(QueryRasterizer& rasterizer, Tegra::GPU& gpu, FenceCache& textures,
                     FenceCache& buffers, FenceCache& queries)
        : FenceManager{rasterizer, gpu, textures, buffers, queries} {}

    Fence CreateFence(bool stubbed) override {
        return std::make_shared<VideoCommon::FenceBase>(stubbed);
    }
    void QueueFence(Fence&) override {}
    bool IsFenceSignaled(Fence&) const override {
        return true;
    }
    void WaitFence(Fence&) override {}
};

class PayloadStreamer final : public VideoCommon::StreamerInterface {
public:
    PayloadStreamer() : StreamerInterface{0} {
        amend_value = 7;
    }

    size_t WriteCounter(VAddr address, bool timestamp, u32 value,
                        std::optional<u32>) override {
        query = VideoCommon::GuestQuery{timestamp, address, value};
        query.flags |= extra_flags;
        return 0;
    }
    VideoCommon::QueryBase* GetQuery(size_t) override {
        return &query;
    }
    void Free(size_t) override {
        ++freed;
    }
    u64 Accumulation() const {
        return accumulation_value;
    }

    VideoCommon::GuestQuery query{false, 0, 0};
    VideoCommon::QueryFlagBits extra_flags{};
    u32 freed{};
};

struct Runtime {
    VideoCommon::StreamerInterface* GetStreamerInterface(VideoCommon::QueryType type) {
        return type == VideoCommon::QueryType::Payload ? &streamer : nullptr;
    }
    void Bind3DEngine(Tegra::Engines::Maxwell3D*) {}

    template <typename T>
    void SyncValues(std::span<T> values) {
        synced.assign(values.begin(), values.end());
        ++syncs;
    }

    PayloadStreamer streamer;
    std::vector<VideoCommon::SyncValuesStruct> synced;
    u32 syncs{};
};

struct Traits {
    using RuntimeType = Runtime;
};

class QueryCache final : public VideoCommon::QueryCacheBase<Traits> {
public:
    using QueryCacheBase::QueryCacheBase;
    using QueryCacheBase::UnregisterPending;

    void UseMemory(Tegra::MemoryManager& memory) {
        gpu_memory = &memory;
    }
};

}

TEST_CASE("High accuracy fences preserve callback order while the worker owns a batch",
          "[video_core][nx2_render_follower][fences]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Tegra::GPU gpu{system, false, false};
    QueryRasterizer rasterizer;
    const auto old_behavior = Settings::values.gpu_fence_behavior.GetValue();
    const auto old_accuracy = Settings::values.current_gpu_accuracy;
    SCOPE_EXIT {
        Settings::values.gpu_fence_behavior.SetValue(old_behavior);
        Settings::values.current_gpu_accuracy = old_accuracy;
    };
    Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::High;
    Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Default);
    FenceCache textures, buffers, queries;
    std::latch running{1};
    std::latch resume{1};
    std::atomic<u32> order{};
    TestFenceManager manager{rasterizer, gpu, textures, buffers, queries};
    manager.SignalFence([&] {
        running.count_down();
        resume.wait();
        order = 1;
    }, true);
    running.wait();
    manager.SyncOperation([&] { order = order * 10 + 2; });
    manager.SignalFence([&] { order = order * 10 + 3; });
    CHECK(order.load() == 0);
    resume.count_down();
    manager.WaitPendingFences(true);
    CHECK(order.load() == 123);

    buffers.pending = true;
    textures.pending = true;
    queries.pending = true;
    manager.SyncOperation([&] { order = order * 10 + 4; });
    manager.KickPendingFences();
    manager.WaitPendingFences(true);
    CHECK(order.load() == 1234);
    CHECK(textures.popped.load() == 1);
    CHECK(buffers.popped.load() == 1);
    CHECK(queries.popped.load() == 5);
    CHECK(queries.committed.load() == queries.popped.load());
}

TEST_CASE("Nx2Perf compute: reused payload upload scratch preserves query filtering",
          "[video_core][nx2_perf][compute_path]") {
    Runtime runtime;
    VideoCommon::GuestStreamer<Traits> streamer{0, runtime};
    VideoCommon::StreamerInterface& interface = streamer;
    for (u32 iteration = 0; iteration < 64; ++iteration) {
        std::vector<size_t> ids;
        std::vector<VideoCommon::SyncValuesStruct> expected;
        const u32 count = iteration % 13;
        for (u32 index = 0; index < count; ++index) {
            const u64 address = 0x1000 + index * 16;
            const u32 value = iteration * 100 + index;
            const bool timestamp = (index & 1) != 0;
            const size_t id = interface.WriteCounter(address, timestamp, value);
            ids.push_back(id);
            if (index % 4 == 0) {
                interface.GetQuery(id)->flags |= VideoCommon::QueryFlagBits::IsInvalidated;
            } else if (index % 4 == 1) {
                interface.GetQuery(id)->flags |= VideoCommon::QueryFlagBits::IsRewritten;
            } else {
                expected.push_back({address, value, timestamp ? 8U : 4U});
            }
        }
        REQUIRE(interface.HasPendingSync() == (count != 0));
        const u32 syncs = runtime.syncs;
        streamer.SyncWrites();
        REQUIRE_FALSE(interface.HasPendingSync());
        REQUIRE(runtime.syncs == syncs + (expected.empty() ? 0U : 1U));
        if (!expected.empty()) {
            REQUIRE(runtime.synced.size() == expected.size());
            for (size_t index = 0; index < expected.size(); ++index) {
                REQUIRE(runtime.synced[index].address == expected[index].address);
                REQUIRE(runtime.synced[index].value == expected[index].value);
                REQUIRE(runtime.synced[index].size == expected[index].size);
            }
        }
        for (size_t index = 0; index < ids.size(); ++index) {
            REQUIRE(True(interface.GetQuery(ids[index])->flags &
                         VideoCommon::QueryFlagBits::IsHostSynced) == (index % 4 >= 2));
            interface.Free(ids[index]);
        }
        streamer.SyncWrites();
        REQUIRE(runtime.syncs == syncs + (expected.empty() ? 0U : 1U));
    }
}

TEST_CASE("Nx2Perf compute: query callbacks preserve immediate and deferred writes",
          "[video_core][nx2_perf][compute_path]") {
    using VideoCommon::QueryFlagBits;
    using VideoCommon::QueryPropertiesFlags;
    using VideoCommon::QueryType;
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    u8* page = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
    table.entries.GetAndFault(4).Store(false, Common::PageType::Memory, 1,
                                     reinterpret_cast<uintptr_t>(page) - 0x4000);
    process.GetMemory().SetCurrentPageTable(process);
    Tegra::MaxwellDeviceMemoryManager device_memory{system.DeviceMemory()};
    const auto asid = device_memory.RegisterProcess(&process.GetMemory());
    device_memory.Map(0x1000, 0x4000, 0x1000, asid);
    QueryRasterizer rasterizer;
    device_memory.BindInterface(&rasterizer);
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    memory.BindRasterizer(&rasterizer);
    memory.Map(0x10000, 0x1000, 0x1000, Tegra::PTEKind::PITCH, false);
    Tegra::GPU gpu{system, false, false};
    Runtime runtime;
    QueryCache cache{gpu, rasterizer, device_memory, runtime};
    cache.UseMemory(memory);

    const auto old_behavior = Settings::values.gpu_fence_behavior.GetValue();
    const auto old_accuracy = Settings::values.current_gpu_accuracy;
    SCOPE_EXIT {
        Settings::values.gpu_fence_behavior.SetValue(old_behavior);
        Settings::values.current_gpu_accuracy = old_accuracy;
    };
    for (const auto accuracy : {Settings::GpuAccuracy::Low, Settings::GpuAccuracy::High}) {
        Settings::values.current_gpu_accuracy = accuracy;
        for (const auto behavior : {Settings::GpuFenceBehavior::Default,
                                    Settings::GpuFenceBehavior::Immediate,
                                    Settings::GpuFenceBehavior::Balanced,
                                    Settings::GpuFenceBehavior::Accurate}) {
            Settings::values.gpu_fence_behavior.SetValue(behavior);
            rasterizer.defer = Settings::IsGPUFenceBehaviorDefault()
                                   ? Settings::IsGPULevelHigh()
                                   : Settings::IsGPUFenceBehaviorBalanced() ||
                                         Settings::IsGPUFenceBehaviorAccurate();
            for (const bool invalidated : {false, true}) {
                for (u32 payload : {0U, 1U, 0xfffffff9U, 0xffffffffU}) {
                    CAPTURE(accuracy, behavior, invalidated, payload);
                    std::memset(page, 0x5a, 16);
                    runtime.streamer.extra_flags = invalidated ? QueryFlagBits::IsInvalidated
                                                              : QueryFlagBits{};
                    const u32 freed_before = runtime.streamer.freed;
                    const u32 fences_before = rasterizer.fences;
                    cache.CounterReport(0x10000, QueryType::Payload,
                                        QueryPropertiesFlags::IsAFence, payload, 0);
                    REQUIRE(rasterizer.fences == fences_before + 1);
                    CHECK(cache.HasPendingReports(0x1000, 4) == rasterizer.defer);
                    if (rasterizer.defer) {
                        REQUIRE(device_memory.Read<u32>(0x1000) == 0x5a5a5a5aU);
                        REQUIRE(runtime.streamer.freed == freed_before);
                        REQUIRE(rasterizer.pending.size() == 1);
                        rasterizer.pending.front()();
                        rasterizer.pending.clear();
                        cache.UnregisterPending();
                    } else {
                        REQUIRE(rasterizer.pending.empty());
                    }
                    REQUIRE(runtime.streamer.freed == freed_before + 1);
                    CHECK_FALSE(cache.HasPendingReports(0x1000, 4));
                    REQUIRE(device_memory.Read<u32>(0x1000) ==
                            (invalidated ? 0x5a5a5a5aU : payload + 7U));
                    REQUIRE(device_memory.Read<u32>(0x1004) == 0x5a5a5a5aU);
                    if (!invalidated) {
                        REQUIRE(runtime.streamer.Accumulation() == u64{payload} + 7);
                    }
                }
            }
        }
    }
}

TEST_CASE("Nx2Perf compute: a delivered report is not republished over a cpu reset",
          "[video_core][query_cache]") {
    using VideoCommon::QueryPropertiesFlags;
    using VideoCommon::QueryType;
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    u8* page = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
    table.entries.GetAndFault(4).Store(false, Common::PageType::Memory, 1,
                                     reinterpret_cast<uintptr_t>(page) - 0x4000);
    process.GetMemory().SetCurrentPageTable(process);
    Tegra::MaxwellDeviceMemoryManager device_memory{system.DeviceMemory()};
    const auto asid = device_memory.RegisterProcess(&process.GetMemory());
    device_memory.Map(0x1000, 0x4000, 0x1000, asid);
    QueryRasterizer rasterizer;
    device_memory.BindInterface(&rasterizer);
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    memory.BindRasterizer(&rasterizer);
    memory.Map(0x10000, 0x1000, 0x1000, Tegra::PTEKind::PITCH, false);
    Tegra::GPU gpu{system, false, false};
    Runtime runtime;
    QueryCache cache{gpu, rasterizer, device_memory, runtime};
    cache.UseMemory(memory);
    const auto old_behavior = Settings::values.gpu_fence_behavior.GetValue();
    const auto old_accuracy = Settings::values.current_gpu_accuracy;
    SCOPE_EXIT {
        Settings::values.gpu_fence_behavior.SetValue(old_behavior);
        Settings::values.current_gpu_accuracy = old_accuracy;
    };
    Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::High;
    Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Default);
    rasterizer.defer = true;
    SECTION("drop a four-byte result when the device backing no longer exists") {
        std::memset(page, 0x5a, sizeof(u32));
        const auto freed_before = runtime.streamer.freed;
        cache.CounterReport(0x10000, QueryType::Payload, QueryPropertiesFlags::IsAFence, 5, 0);
        REQUIRE(rasterizer.pending.size() == 1);
        device_memory.Unmap(0x1000, 0x1000);
        rasterizer.pending.front()();
        rasterizer.pending.clear();
        CHECK(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsInvalidated));
        CHECK_FALSE(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsGuestSynced));
        u32 unchanged{};
        std::memcpy(&unchanged, page, sizeof(unchanged));
        CHECK(unchanged == 0x5a5a5a5aU);
        CHECK_FALSE(cache.SemiFlushRegion(0x1000, sizeof(u32)));
        cache.UnregisterPending();
        CHECK(runtime.streamer.freed == freed_before + 1);
        cache.CounterReport(0x10000, QueryType::Payload, QueryPropertiesFlags::IsAFence, 5, 0);
        CHECK(rasterizer.pending.empty());
        CHECK_FALSE(cache.HasPendingReports(0x1000, 4));
    }
    SECTION("retire a posted report if the mapping disappears before recording") {
        const QueryCache::PostedReport posted{0x1000, true};
        cache.NotePendingReport(posted.device);
        REQUIRE(cache.HasPendingReports(posted.device, 4));
        device_memory.Unmap(posted.device, 0x1000);
        cache.CounterReport(0x10000, QueryType::Payload, QueryPropertiesFlags::IsAFence, 5, 0,
                            &posted);
        CHECK(rasterizer.pending.empty());
        CHECK_FALSE(cache.HasPendingReports(posted.device, 4));
    }
    SECTION("keep replacement memory untouched when a posted report lands") {
        const auto flags = GENERATE(QueryPropertiesFlags::IsAFence,
                                    QueryPropertiesFlags::IsAFence | QueryPropertiesFlags::HasTimeout);
        u8* const replacement = page + 0x1000;
        table.entries.GetAndFault(5).Store(false, Common::PageType::Memory, 1,
                                         reinterpret_cast<uintptr_t>(replacement) - 0x5000);
        std::memset(page, 0x5a, 16);
        std::memset(replacement, 0xa5, 16);
        const QueryCache::PostedReport posted{0x1000, true};
        cache.NotePendingReport(posted.device);
        cache.CounterReport(0x10000, QueryType::Payload, flags, 5, 0, &posted);
        REQUIRE(rasterizer.pending.size() == 1);
        device_memory.Unmap(posted.device, 0x1000);
        device_memory.Map(posted.device, 0x5000, 0x1000, asid);
        REQUIRE(device_memory.GetPointer<u8>(posted.device) == replacement);
        rasterizer.pending.front()();
        rasterizer.pending.clear();
        CHECK_FALSE(cache.HasPendingReports(posted.device, 16));
        CHECK(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsInvalidated));
        CHECK_FALSE(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsGuestSynced));
        for (size_t i = 0; i < 16; ++i) {
            CHECK(page[i] == 0x5a);
            CHECK(replacement[i] == 0xa5);
        }
        cache.UnregisterPending();
    }
    SECTION("an immediate posted value requires a mapped timestamp") {
        Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::Low;
        const QueryCache::PostedReport posted{0x1ff8, true};
        constexpr u64 untouched = 0x5a5a5a5a5a5a5a5aULL;
        device_memory.Write<u64>(posted.device, untouched);
        cache.NotePendingReport(posted.device);
        cache.CounterReport(0x10ff8, QueryType::Payload, QueryPropertiesFlags::HasTimeout, 5, 0,
                            &posted);
        CHECK(rasterizer.pending.empty());
        CHECK_FALSE(cache.HasPendingReports(posted.device, 16));
        CHECK(device_memory.Read<u64>(posted.device) == untouched);
        cache.NotePendingReport(0x1000);
        const QueryCache::PostedReport mapped{0x1000, true};
        device_memory.Write<u64>(0x1008, untouched);
        cache.CounterReport(0x10000, QueryType::Payload, QueryPropertiesFlags::HasTimeout, 5, 0,
                            &mapped);
        CHECK_FALSE(cache.HasPendingReports(mapped.device, 16));
        CHECK(device_memory.Read<u64>(mapped.device) == 5U);
        CHECK(device_memory.Read<u64>(0x1008) != untouched);
    }
    SECTION("a posted timestamp and its value must land together across pages") {
        const bool remap_stamp = GENERATE(false, true);
        CAPTURE(remap_stamp);
        u8* const stamp = page + 0x2000;
        u8* const replacement = page + 0x3000;
        table.entries.GetAndFault(5).Store(false, Common::PageType::Memory, 1,
                                         reinterpret_cast<uintptr_t>(stamp) - 0x5000);
        table.entries.GetAndFault(6).Store(false, Common::PageType::Memory, 1,
                                         reinterpret_cast<uintptr_t>(replacement) - 0x6000);
        device_memory.Map(0x2000, 0x5000, 0x1000, asid);
        const QueryCache::PostedReport posted{0x1ff8, true};
        constexpr u64 untouched = 0x5a5a5a5a5a5a5a5aULL;
        device_memory.Write<u64>(posted.device, untouched);
        device_memory.Write<u64>(0x2000, untouched);
        std::memcpy(replacement, &untouched, sizeof(untouched));
        cache.NotePendingReport(posted.device);
        cache.CounterReport(0x10ff8, QueryType::Payload,
                            QueryPropertiesFlags::IsAFence | QueryPropertiesFlags::HasTimeout, 5, 0,
                            &posted);
        REQUIRE(rasterizer.pending.size() == 1);
        if (remap_stamp) {
            device_memory.Unmap(0x2000, 0x1000);
            device_memory.Map(0x2000, 0x6000, 0x1000, asid);
            REQUIRE(device_memory.GetPointer<u8>(0x2000) == replacement);
        }
        rasterizer.pending.front()();
        rasterizer.pending.clear();
        CHECK_FALSE(cache.HasPendingReports(posted.device, 16));
        CHECK(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsInvalidated) ==
              remap_stamp);
        CHECK(True(runtime.streamer.query.flags & VideoCommon::QueryFlagBits::IsGuestSynced) ==
              !remap_stamp);
        CHECK(device_memory.Read<u64>(posted.device) == (remap_stamp ? untouched : 12U));
        CHECK((std::memcmp(stamp, &untouched, sizeof(untouched)) == 0) == remap_stamp);
        CHECK(std::memcmp(replacement, &untouched, sizeof(untouched)) == 0);
        cache.UnregisterPending();
    }
    SECTION("preserve a cpu reset after normal delivery") {
        std::memset(page, 0, 16);
        const QueryCache::PostedReport posted{0x1000, true};
        cache.NotePendingReport(posted.device);
        cache.CounterReport(0x10000, QueryType::Payload, QueryPropertiesFlags::IsAFence, 5, 0,
                            &posted);
        REQUIRE(rasterizer.pending.size() == 1);
        CHECK(cache.HasPendingReports(0x1000, 4));
        CHECK_FALSE(cache.SemiFlushRegion(0x1000, sizeof(u32)));
        CHECK(device_memory.Read<u32>(0x1000) == 5U);
        rasterizer.pending.front()();
        rasterizer.pending.clear();
        CHECK_FALSE(cache.HasPendingReports(0x1000, 4));
        REQUIRE(device_memory.Read<u32>(0x1000) == 12U);
        device_memory.Write<u32>(0x1000, 0U);
        REQUIRE(device_memory.Read<u32>(0x1000) == 0U);
        CHECK_FALSE(cache.SemiFlushRegion(0x1000, sizeof(u32)));
        CHECK(device_memory.Read<u32>(0x1000) == 0U);
        cache.UnregisterPending();
    }
}

TEST_CASE("Posted reports share slots until the last overlapping write lands",
          "[video_core][nx2_render_follower][query_cache]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Tegra::MaxwellDeviceMemoryManager device_memory{system.DeviceMemory()};
    QueryRasterizer rasterizer;
    Tegra::GPU gpu{system, false, false};
    Runtime runtime;
    QueryCache cache{gpu, rasterizer, device_memory, runtime};

    cache.NotePendingReport(0x1ffc);
    cache.NotePendingReport(0x1ffc);
    cache.NotePendingReport(0x2000);
    CHECK_FALSE(cache.HasPendingReports(0x1ffc, 0));
    CHECK_FALSE(cache.HasPendingReports(0x1fe0, 16));
    CHECK(cache.HasPendingReports(0x1ffc, 4));
    CHECK(cache.HasPendingReports(0x2000, 4));
    CHECK_FALSE(cache.HasPendingReports(0x2010, 4));
    CHECK(cache.NoteReportLanded(0x1ffc));
    CHECK(cache.HasPendingReports(0x1ffc, 4));
    CHECK(cache.NoteReportLanded(0x1ffc));
    CHECK_FALSE(cache.NoteReportLanded(0x1ffc));
    CHECK_FALSE(cache.HasPendingReports(0x1ffc, 4));
    CHECK(cache.HasPendingReports(0x1ffc, 8));
    CHECK(cache.NoteReportLanded(0x2000));
    CHECK_FALSE(cache.HasPendingReports(0x1000, 0x2000));
}
