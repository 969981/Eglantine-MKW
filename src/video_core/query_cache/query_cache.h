// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include "common/container/unordered_map.h"
#include <utility>

#include "common/assert.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/switches.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_perf.h"
#include "video_core/query_cache/bank_base.h"
#include "video_core/query_cache/query_base.h"
#include "video_core/query_cache/query_cache_base.h"
#include "video_core/query_cache/query_stream.h"
#include "video_core/query_cache/types.h"

namespace VideoCommon {

using Maxwell = Tegra::Engines::Maxwell3D;

struct SyncValuesStruct {
    VAddr address;
    u64 value;
    u64 size;

    static constexpr bool GeneratesBaseBuffer = true;
};

template <typename Traits>
class GuestStreamer : public SimpleStreamer<GuestQuery> {
public:
    using RuntimeType = typename Traits::RuntimeType;

    GuestStreamer(size_t id_, RuntimeType& runtime_)
        : SimpleStreamer<GuestQuery>(id_), runtime{runtime_} {}

    virtual ~GuestStreamer() = default;

    size_t WriteCounter(VAddr address, bool has_timestamp, u32 value,
                        std::optional<u32> subreport = std::nullopt) override {
        auto new_id = BuildQuery(has_timestamp, address, static_cast<u64>(value));
        pending_sync.push_back(new_id);
        return new_id;
    }

    bool HasPendingSync() const override {
        return !pending_sync.empty();
    }

    void SyncWrites() override {
        if (pending_sync.empty()) {
            return;
        }
        std::vector<SyncValuesStruct> local_values;
        auto& sync_values = Nx2Perf::On(Nx2Perf::Opt::QueryUploadScratch) && !Nx2Perf::Verify()
                                ? sync_values_stash
                                : local_values;
        sync_values.clear();
        sync_values.reserve(pending_sync.size());
        for (size_t pending_id : pending_sync) {
            auto& query = slot_queries[pending_id];
            if (True(query.flags & QueryFlagBits::IsRewritten) ||
                True(query.flags & QueryFlagBits::IsInvalidated)) {
                continue;
            }
            query.flags |= QueryFlagBits::IsHostSynced;
            sync_values.emplace_back(SyncValuesStruct{
                .address = query.guest_address,
                .value = query.value,
                .size = static_cast<u64>(True(query.flags & QueryFlagBits::HasTimestamp) ? 8 : 4)});
        }
        pending_sync.clear();
        if (sync_values.size() > 0) {
            runtime.template SyncValues<SyncValuesStruct>(sync_values);
        }
    }

private:
    RuntimeType& runtime;
    std::deque<size_t> pending_sync;
    std::vector<SyncValuesStruct> sync_values_stash;
};

template <typename Traits>
class StubStreamer : public GuestStreamer<Traits> {
public:
    using RuntimeType = typename Traits::RuntimeType;

    StubStreamer(size_t id_, RuntimeType& runtime_, u32 stub_value_)
        : GuestStreamer<Traits>(id_, runtime_), stub_value{stub_value_} {}

    ~StubStreamer() override = default;

    size_t WriteCounter(VAddr address, bool has_timestamp, [[maybe_unused]] u32 value,
                        std::optional<u32> subreport = std::nullopt) override {
        size_t new_id =
            GuestStreamer<Traits>::WriteCounter(address, has_timestamp, stub_value, subreport);
        return new_id;
    }

private:
    u32 stub_value;
};

template <typename Traits>
struct QueryCacheBase<Traits>::QueryCacheBaseImpl {
    using RuntimeType = typename Traits::RuntimeType;

    QueryCacheBaseImpl(QueryCacheBase<Traits>* owner_, VideoCore::RasterizerInterface& rasterizer_,
                       Tegra::MaxwellDeviceMemoryManager& device_memory_, RuntimeType& runtime_,
                       Tegra::GPU& gpu_)
        : owner{owner_}, rasterizer{rasterizer_}, device_memory{device_memory_}, runtime{runtime_},
          gpu{gpu_} {
        streamer_mask = 0;
        for (size_t i = 0; i < static_cast<size_t>(QueryType::MaxQueryTypes); i++) {
            streamers[i] = runtime.GetStreamerInterface(static_cast<QueryType>(i));
            if (streamers[i]) {
                streamer_mask |= 1ULL << streamers[i]->GetId();
            }
        }
    }

    template <typename Func>
    void ForEachStreamerIn(u64 mask, Func&& func) {
        static constexpr bool RETURNS_BOOL =
            std::is_same_v<std::invoke_result<Func, StreamerInterface*>, bool>;
        while (mask != 0) {
            size_t position = std::countr_zero(mask);
            mask &= ~(1ULL << position);
            if constexpr (RETURNS_BOOL) {
                if (func(streamers[position])) {
                    return;
                }
            } else {
                func(streamers[position]);
            }
        }
    }

    template <typename Func>
    void ForEachStreamer(Func&& func) {
        ForEachStreamerIn(streamer_mask, func);
    }

    QueryBase* ObtainQuery(QueryCacheBase<Traits>::QueryLocation location) {
        size_t which_stream = location.stream_id.Value();
        auto* streamer = streamers[which_stream];
        if (!streamer) {
            return nullptr;
        }
        return streamer->GetQuery(location.query_id.Value());
    }

    struct ReportTarget {
        u8* value;
        u8* stamp;

        bool operator==(const ReportTarget&) const = default;
    };

    ReportTarget ResolveReportTarget(DAddr address, bool timestamped) {
        auto* const value = device_memory.GetSpan(address, timestamped ? sizeof(u64) : sizeof(u32));
        auto* const stamp = timestamped && value
                                ? device_memory.GetSpan(address + sizeof(u64), sizeof(u64))
                                : nullptr;
        return {value, stamp};
    }

    bool WriteReport(DAddr address, ReportTarget target, u64 value, bool write_value) {
        const bool timestamped = target.stamp != nullptr;
        const u64 timestamp = timestamped ? gpu.GetTicks() : 0;
        const auto lock = device_memory.LockMappingsForRead();
        const auto current = ResolveReportTarget(address, timestamped);
        if (current != target) {
            return false;
        }
        if (timestamped) {
            std::memcpy(current.stamp, &timestamp, sizeof(timestamp));
            if (write_value) {
                std::memcpy(current.value, &value, sizeof(value));
            }
        } else if (write_value) {
            const u32 payload = static_cast<u32>(value);
            std::memcpy(current.value, &payload, sizeof(payload));
        }
        return true;
    }

    QueryCacheBase<Traits>* owner;
    VideoCore::RasterizerInterface& rasterizer;
    Tegra::MaxwellDeviceMemoryManager& device_memory;
    RuntimeType& runtime;
    Tegra::GPU& gpu;
    std::array<StreamerInterface*, static_cast<size_t>(QueryType::MaxQueryTypes)> streamers;
    u64 streamer_mask;
    std::mutex flush_guard;
    std::deque<u64> flushes_pending;
    std::vector<QueryCacheBase<Traits>::QueryLocation> pending_unregister;
    std::array<std::vector<size_t>, static_cast<size_t>(QueryType::MaxQueryTypes)>
        unregister_scratch;
};

template <typename Traits>
QueryCacheBase<Traits>::QueryCacheBase(Tegra::GPU& gpu_,
                                       VideoCore::RasterizerInterface& rasterizer_,
                                       Tegra::MaxwellDeviceMemoryManager& device_memory_,
                                       RuntimeType& runtime_)
    : cached_queries{} {
    impl = std::make_unique<QueryCacheBase<Traits>::QueryCacheBaseImpl>(
        this, rasterizer_, device_memory_, runtime_, gpu_);
}

template <typename Traits>
QueryCacheBase<Traits>::~QueryCacheBase() = default;

template <typename Traits>
void QueryCacheBase<Traits>::CounterEnable(QueryType counter_type, bool is_enabled) {
    std::scoped_lock streamer_lock{streamer_mutex};
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNREACHABLE();
        return;
    }
    if (is_enabled) {
        streamer->StartCounter();
    } else {
        streamer->PauseCounter();
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterClose(QueryType counter_type) {
    std::scoped_lock streamer_lock{streamer_mutex};
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNREACHABLE();
        return;
    }
    streamer->CloseCounter();
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterReset(QueryType counter_type) {
    std::scoped_lock streamer_lock{streamer_mutex};
    size_t index = static_cast<size_t>(counter_type);
    StreamerInterface* streamer = impl->streamers[index];
    if (!streamer) [[unlikely]] {
        UNIMPLEMENTED();
        return;
    }
    streamer->ResetCounter();
}

template <typename Traits>
void QueryCacheBase<Traits>::BindToChannel(s32 id) {
    VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo>::BindToChannel(id);
    impl->runtime.Bind3DEngine(maxwell3d);
}

template <typename Traits>
Tegra::Engines::Maxwell3D* QueryCacheBase<Traits>::SwapMaxwell3D(
    Tegra::Engines::Maxwell3D* engine) {
    auto* const old = maxwell3d;
    maxwell3d = engine;
    impl->runtime.Bind3DEngine(engine);
    return old;
}

template <typename Traits>
void QueryCacheBase<Traits>::CounterReport(GPUVAddr addr, QueryType counter_type,
                                           QueryPropertiesFlags flags, u32 payload, u32 subreport,
                                           const PostedReport* posted) {
    std::scoped_lock streamer_lock{streamer_mutex};
    const bool has_timestamp = True(flags & QueryPropertiesFlags::HasTimeout);
    const bool is_fence = True(flags & QueryPropertiesFlags::IsAFence);
    static const GPUVAddr watch = [] {
        const char* value = Common::Switch::Get("EDEN_NX2_SEM_WATCH");
        return value ? GPUVAddr{std::strtoull(value, nullptr, 16)} : GPUVAddr{};
    }();
    if (static const bool trace = Common::Switch::Get("EDEN_NX2_QUERY_TRACE") != nullptr;
        trace || (watch != 0 && (addr & ~GPUVAddr{0xf}) == watch)) {
        LOG_INFO(HW_GPU, "nx2 report addr={:#x} type={} flags={:#x} payload={:#x} as={} device={:#x}", addr,
                 static_cast<u32>(counter_type), static_cast<u32>(flags), payload, gpu_memory->GetID(),
                 gpu_memory->GpuToCpuAddress(addr).value_or(0));
    }
    if (!Tegra::g_nx2_writing_mirror &&
        Tegra::Nx2NoteSemaphoreRelease(
            addr, True(flags & QueryPropertiesFlags::HasTimeout) ? 16 : sizeof(u32))) {
        LOG_INFO(HW_GPU, "Switch 2 semaphore {:#x} has releases of its own: no mirror copies into it",
                 addr);
    }
    size_t streamer_id = static_cast<size_t>(counter_type);
    auto* streamer = impl->streamers[streamer_id];
    if (streamer == nullptr) [[unlikely]] {
        counter_type = QueryType::Payload;
        payload = 1U;
        streamer_id = static_cast<size_t>(counter_type);
        streamer = impl->streamers[streamer_id];
    }
    const auto cpu_addr_opt =
        posted ? std::optional{posted->device} : gpu_memory->GpuToCpuAddress(addr);
    if (!cpu_addr_opt) [[unlikely]] {
        return;
    }
    const DAddr cpu_addr = *cpu_addr_opt;
    const auto target = [&] {
        const auto lock = impl->device_memory.LockMappingsForRead();
        return impl->ResolveReportTarget(cpu_addr, has_timestamp);
    }();
    if (!target.value || (has_timestamp && !target.stamp)) {
        if (posted && posted->pending_noted) {
            NoteReportLanded(cpu_addr);
        }
        return;
    }
    if (!posted && (is_fence || Settings::IsGPULevelHigh())) {
        GpuSplit::Get().NoteFencedWrite(cpu_addr, has_timestamp ? 16 : 4);
    }
    if constexpr (requires { impl->runtime.InvalidateHostQuery(cpu_addr); }) {
        impl->runtime.InvalidateHostQuery(cpu_addr);
    }
    if (!is_fence && !Settings::IsGPULevelHigh() && counter_type == QueryType::Payload) {
        if (impl->WriteReport(cpu_addr, target, payload, true)) {
            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(cpu_addr, payload);
        }
        if (posted && posted->pending_noted) {
            NoteReportLanded(cpu_addr);
        }
        return;
    }
    if (!posted || !posted->pending_noted) {
        NotePendingReport(cpu_addr);
    }
    const size_t new_query_id = streamer->WriteCounter(cpu_addr, has_timestamp, payload, subreport);
    auto* query = streamer->GetQuery(new_query_id);
    if (is_fence) {
        query->flags |= QueryFlagBits::IsFence;
    }
    QueryLocation query_location{};
    query_location.stream_id.Assign(static_cast<u32>(streamer_id));
    query_location.query_id.Assign(static_cast<u32>(new_query_id));
    const auto gen_caching_indexing = [](VAddr cur_addr) {
        return std::make_pair<u64, u32>(cur_addr >> Core::DEVICE_PAGEBITS,
                                        static_cast<u32>(cur_addr & Core::DEVICE_PAGEMASK));
    };
    const bool is_synced =
        (Settings::IsGPUFenceBehaviorDefault()
             ? !Settings::IsGPULevelHigh()
             : !Settings::IsGPUFenceBehaviorBalanced() && !Settings::IsGPUFenceBehaviorAccurate()) &&
        is_fence;
    const u16 settle_slot = static_cast<u16>(Tegra::Nx2AsyncReportSlot(cpu_addr));
    const u64 operation_data = static_cast<u64>(query_location.raw) |
                               (static_cast<u64>(settle_slot) << 32) |
                               (static_cast<u64>(is_synced) << 48);
    auto operation_fn = [this, operation_data, report_addr = cpu_addr, target] {
        const QueryLocation location{
            .raw = static_cast<u32>(operation_data)};
        const u16 completion_slot = static_cast<u16>(operation_data >> 32);
        const bool synced = ((operation_data >> 48) & 1) != 0;
        struct Settle {
            u16 slot;
            ~Settle() {
                Tegra::g_nx2_async_reports_completed[slot].fetch_add(1,
                                                                     std::memory_order_release);
                Tegra::g_nx2_async_reports_pending.fetch_sub(1, std::memory_order_release);
            }
        } const settle{completion_slot};
        SCOPE_EXIT {
            NoteReportLanded(report_addr);
        };
        std::unique_lock result_lock{cache_mutex};
        QueryBase* const query_base = impl->ObtainQuery(location);
        if (query_base == nullptr) {
            return;
        }
        if (True(query_base->flags & QueryFlagBits::IsInvalidated)) {
            Tegra::Nx2SemaphoreWaiters::Get().Note(
                query_base->guest_address, static_cast<u32>(query_base->value),
                Tegra::Nx2SemaphoreWaiters::Event::Dropped);
            if (!synced) [[likely]] {
                impl->pending_unregister.push_back(location);
            }
            return;
        }
        if (False(query_base->flags & QueryFlagBits::IsFinalValueSynced)) [[unlikely]] {
            LOG_ERROR(HW_GPU,
                      "Query report value not synchronized. Consider increasing GPU accuracy.");
            if (!synced) [[likely]] {
                impl->pending_unregister.push_back(location);
            }
            return;
        }
        auto* const op_streamer = impl->streamers[location.stream_id.Value()];
        query_base->value += op_streamer->GetAmendValue();
        op_streamer->SetAccumulationValue(query_base->value);
        const DAddr query_cpu_addr = query_base->guest_address;
        const bool write_result = !HostQueryReadbackEnabled() ||
            False(query_base->flags &
                  (QueryFlagBits::IsHostReadPublished | QueryFlagBits::IsRewritten));
        if ((target.stamp || write_result) &&
            !impl->WriteReport(query_cpu_addr, target, query_base->value, write_result)) {
            query_base->flags |= QueryFlagBits::IsInvalidated;
            Tegra::Nx2SemaphoreWaiters::Get().Note(
                query_cpu_addr, static_cast<u32>(query_base->value),
                Tegra::Nx2SemaphoreWaiters::Event::Dropped);
            if (!synced) {
                impl->pending_unregister.push_back(location);
            }
            return;
        }
        if (write_result ||
            (HostQueryReadbackEnabled() &&
             True(query_base->flags & QueryFlagBits::IsHostReadPublished))) {
            query_base->flags |= QueryFlagBits::IsGuestSynced;
        }
        if (!HostQueryReadbackEnabled() ||
            False(query_base->flags & QueryFlagBits::IsRewritten)) {
            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(query_cpu_addr,
                                                      static_cast<u32>(query_base->value));
        }
        if (!synced) [[likely]] {
            impl->pending_unregister.push_back(location);
        }
    };
    std::function<void()> operation(std::move(operation_fn));
    Tegra::Nx2SemaphoreWaiters::Get().Note(cpu_addr, payload,
                                           Tegra::Nx2SemaphoreWaiters::Event::Queued);
    Tegra::g_nx2_async_reports_issued[settle_slot].fetch_add(1, std::memory_order_release);
    Tegra::g_nx2_async_reports_pending.fetch_add(1, std::memory_order_release);
    if (is_fence) {
        impl->rasterizer.SignalFence(std::move(operation));
    } else {
        impl->rasterizer.SyncOperation(std::move(operation));
    }
    if (is_synced) {
        streamer->Free(new_query_id);
        return;
    }
    auto [cont_addr, base] = gen_caching_indexing(cpu_addr);
    {
        std::scoped_lock lock(cache_mutex);
        auto it1 = cached_queries.try_emplace(cont_addr);
        page_filter.Mark(cpu_addr, 16);
        auto& sub_container = it1.first->second;
        static constexpr bool one_probe = true;
        if (one_probe) {
            auto [it_current, inserted] = sub_container.try_emplace(base, query_location);
            if (!inserted) {
                auto* old_query = impl->ObtainQuery(it_current->second);
                old_query->flags |= QueryFlagBits::IsRewritten;
                it_current->second = query_location;
            }
        } else {
            auto it_current = sub_container.find(base);
            if (it_current == sub_container.end()) {
                sub_container.insert_or_assign(base, query_location);
                return;
            }
            auto* old_query = impl->ObtainQuery(it_current->second);
            old_query->flags |= QueryFlagBits::IsRewritten;
            sub_container.insert_or_assign(base, query_location);
        }
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::UnregisterPending() {
    if (impl->pending_unregister.empty()) {
        return;
    }
    const auto gen_caching_indexing = [](VAddr cur_addr) {
        return std::make_pair<u64, u32>(cur_addr >> Core::DEVICE_PAGEBITS,
                                        static_cast<u32>(cur_addr & Core::DEVICE_PAGEMASK));
    };
    auto& freed = impl->unregister_scratch;
    for (auto& ids : freed) {
        ids.clear();
    }
    {
        std::scoped_lock lock(cache_mutex);
        for (QueryLocation loc : impl->pending_unregister) {
            const auto [streamer_id, query_id] = loc.unpack();
            auto* streamer = impl->streamers[streamer_id];
            if (!streamer) [[unlikely]] {
                continue;
            }
            auto* query = streamer->GetQuery(query_id);
            auto [cont_addr, base] = gen_caching_indexing(query->guest_address);
            auto it1 = cached_queries.find(cont_addr);
            if (it1 != cached_queries.end()) {
                auto it2 = it1->second.find(base);
                if (it2 != it1->second.end()) {
                    if (it2->second.raw == loc.raw) {
                        it1->second.erase(it2);
                        if (it1->second.empty()) {
                            cached_queries.erase(it1);
                        }
                    }
                }
            }
            freed[streamer_id].push_back(query_id);
        }
        impl->pending_unregister.clear();
    }
    for (size_t streamer_id = 0; streamer_id < freed.size(); ++streamer_id) {
        if (!freed[streamer_id].empty()) {
            impl->streamers[streamer_id]->FreeMany(freed[streamer_id]);
        }
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::NotifyWFI() {
    std::scoped_lock streamer_lock{streamer_mutex};
    bool should_sync = false;
    impl->ForEachStreamer(
        [&should_sync](StreamerInterface* streamer) { should_sync |= streamer->HasPendingSync(); });
    if (!should_sync) {
        return;
    }

    impl->ForEachStreamer([](StreamerInterface* streamer) { streamer->PresyncWrites(); });
    impl->runtime.Barriers(true);
    impl->ForEachStreamer([](StreamerInterface* streamer) { streamer->SyncWrites(); });
    impl->runtime.Barriers(false);
}

template <typename Traits>
void QueryCacheBase<Traits>::EndHostConditionalRendering() {
    std::scoped_lock streamer_lock{streamer_mutex};
    impl->runtime.EndHostConditionalRendering();
}

template <typename Traits>
void QueryCacheBase<Traits>::NotifySegment(bool resume) {
    std::scoped_lock streamer_lock{streamer_mutex};
    if (resume) {
        impl->runtime.ResumeHostConditionalRendering();
    } else {
        impl->runtime.PauseHostConditionalRendering();
    }
}

template <typename Traits>
bool QueryCacheBase<Traits>::AccelerateHostConditionalRendering() {
    std::scoped_lock streamer_lock{streamer_mutex};
    bool qc_dirty = false;
    const auto gen_lookup = [this, &qc_dirty](GPUVAddr address) -> VideoCommon::LookupData {
        auto cpu_addr_opt = gpu_memory->GpuToCpuAddress(address);
        if (!cpu_addr_opt) [[unlikely]] {
            return VideoCommon::LookupData{
                .address = 0,
                .found_query = nullptr,
            };
        }
        VAddr cpu_addr = *cpu_addr_opt;
        std::scoped_lock lock(cache_mutex);
        auto it1 = cached_queries.find(cpu_addr >> Core::DEVICE_PAGEBITS);
        if (it1 == cached_queries.end()) {
            return VideoCommon::LookupData{
                .address = cpu_addr,
                .found_query = nullptr,
            };
        }
        auto& sub_container = it1->second;
        auto it_current = sub_container.find(cpu_addr & Core::DEVICE_PAGEMASK);

        if (it_current == sub_container.end()) {
            auto it_current_2 = sub_container.find((cpu_addr & Core::DEVICE_PAGEMASK) + 4);
            if (it_current_2 == sub_container.end()) {
                return VideoCommon::LookupData{
                    .address = cpu_addr,
                    .found_query = nullptr,
                };
            }
            it_current = it_current_2;
        }
        auto* query = impl->ObtainQuery(it_current->second);
        if (!query || True(query->flags & QueryFlagBits::IsInvalidated)) {
            return VideoCommon::LookupData{.address = cpu_addr, .found_query = nullptr};
        }
        qc_dirty |= True(query->flags & QueryFlagBits::IsHostManaged) &&
                    False(query->flags & QueryFlagBits::IsGuestSynced);
        return VideoCommon::LookupData{
            .address = cpu_addr,
            .found_query = query,
        };
    };

    auto& regs = maxwell3d->regs;
    if (regs.render_enable_override != Maxwell::Regs::RenderEnable::Override::UseRenderEnable) {
        impl->runtime.EndHostConditionalRendering();
        return false;
    }
    const ComparisonMode mode = static_cast<ComparisonMode>(regs.render_enable.mode);
    const GPUVAddr address = regs.render_enable.Address();
    switch (mode) {
    case ComparisonMode::True:
        impl->runtime.EndHostConditionalRendering();
        return false;
    case ComparisonMode::False:
        impl->runtime.EndHostConditionalRendering();
        return false;
    case ComparisonMode::Conditional: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        return impl->runtime.HostConditionalRenderingCompareValue(object_1, qc_dirty);
    }
    case ComparisonMode::IfEqual: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        VideoCommon::LookupData object_2{gen_lookup(address + 16)};
        return impl->runtime.HostConditionalRenderingCompareValues(object_1, object_2, qc_dirty,
                                                                   true);
    }
    case ComparisonMode::IfNotEqual: {
        VideoCommon::LookupData object_1{gen_lookup(address)};
        VideoCommon::LookupData object_2{gen_lookup(address + 16)};
        return impl->runtime.HostConditionalRenderingCompareValues(object_1, object_2, qc_dirty,
                                                                   false);
    }
    default:
        return false;
    }
}

template <typename Traits>
void QueryCacheBase<Traits>::CommitAsyncFlushes() {
    std::scoped_lock streamer_lock{streamer_mutex};
    NotifyWFI();

    u64 mask{};
    {
        std::scoped_lock lk(impl->flush_guard);
        impl->ForEachStreamer([&mask](StreamerInterface* streamer) {
            bool local_result = streamer->HasUnsyncedQueries();
            if (local_result) {
                mask |= 1ULL << streamer->GetId();
            }
        });
        impl->flushes_pending.push_back(mask);
    }
    std::function<void()> func([this] { UnregisterPending(); });
    impl->rasterizer.SyncOperation(std::move(func));
    if (mask == 0) {
        return;
    }
    u64 ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            u64 dep_mask = streamer->GetDependentMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            u64 index = streamer->GetId();
            ran_mask |= (1ULL << index);
            mask &= ~(1ULL << index);
            streamer->PushUnsyncedQueries();
        });
    }
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasUncommittedFlushes() const {
    std::scoped_lock streamer_lock{streamer_mutex};
    bool result = false;
    impl->ForEachStreamer([&result](StreamerInterface* streamer) {
        result |= streamer->HasUnsyncedQueries();
        return result;
    });
    return result;
}

template <typename Traits>
bool QueryCacheBase<Traits>::HasPendingFenceWork() const {
    std::scoped_lock streamer_lock{streamer_mutex};
    bool result = false;
    impl->ForEachStreamer([&result](StreamerInterface* streamer) {
        result |= streamer->HasUnsyncedQueries() || streamer->HasPendingSync();
        return result;
    });
    return result;
}

template <typename Traits>
bool QueryCacheBase<Traits>::ShouldWaitAsyncFlushes() {
    std::scoped_lock streamer_lock{streamer_mutex};
    std::scoped_lock lk(impl->flush_guard);
    return !impl->flushes_pending.empty() && impl->flushes_pending.front() != 0ULL;
}

template <typename Traits>
void QueryCacheBase<Traits>::PopAsyncFlushes() {
    std::scoped_lock streamer_lock{streamer_mutex};
    std::unique_lock result_lock{cache_mutex, std::defer_lock};
    if (HostQueryReadbackEnabled()) {
        result_lock.lock();
    }
    u64 mask;
    {
        std::scoped_lock lk(impl->flush_guard);
        mask = impl->flushes_pending.front();
        impl->flushes_pending.pop_front();
    }
    if (mask == 0) {
        return;
    }
    u64 ran_mask = ~mask;
    while (mask) {
        impl->ForEachStreamerIn(mask, [&mask, &ran_mask](StreamerInterface* streamer) {
            u64 dep_mask = streamer->GetDependenceMask();
            if ((dep_mask & ~ran_mask) != 0) {
                return;
            }
            u64 index = streamer->GetId();
            ran_mask |= (1ULL << index);
            mask &= ~(1ULL << index);
            streamer->PopUnsyncedQueries();
        });
    }
}


template <typename Traits>
void QueryCacheBase<Traits>::InvalidateQuery(QueryCacheBase<Traits>::QueryLocation location) {
    auto* query_base = impl->ObtainQuery(location);
    if (!query_base) {
        return;
    }
    query_base->flags |= QueryFlagBits::IsInvalidated;
}

template <typename Traits>
bool QueryCacheBase<Traits>::IsQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    auto* query_base = impl->ObtainQuery(location);
    if (!query_base || True(query_base->flags & QueryFlagBits::IsInvalidated)) {
        return false;
    }
    return True(query_base->flags & QueryFlagBits::IsHostManaged) &&
           False(query_base->flags & QueryFlagBits::IsGuestSynced);
}

template <typename Traits>
bool QueryCacheBase<Traits>::SemiFlushQueryDirty(QueryCacheBase<Traits>::QueryLocation location) {
    auto* query_base = impl->ObtainQuery(location);
    if (!query_base || True(query_base->flags & QueryFlagBits::IsInvalidated)) {
        return false;
    }
    if (HostQueryReadbackEnabled() &&
        True(query_base->flags & QueryFlagBits::IsHostReadPublished)) {
        return true;
    }
    if (True(query_base->flags & QueryFlagBits::IsFinalValueSynced) &&
        False(query_base->flags & QueryFlagBits::IsGuestSynced)) {
        auto* ptr = impl->device_memory.template GetPointer<u8>(query_base->guest_address);
        if (True(query_base->flags & QueryFlagBits::HasTimestamp)) {
            std::memcpy(ptr, &query_base->value, sizeof(query_base->value));
            return false;
        }
        u32 value_l = static_cast<u32>(query_base->value);
        std::memcpy(ptr, &value_l, sizeof(value_l));
        return false;
    }
    return True(query_base->flags & QueryFlagBits::IsHostManaged) &&
           False(query_base->flags & QueryFlagBits::IsGuestSynced);
}

template <typename Traits>
bool QueryCacheBase<Traits>::TryFlushHostQueryRegion(VAddr addr, std::size_t size) {
    if constexpr (requires { impl->runtime.TryReadHostQuery(DAddr{}, std::span<u8>{}); }) {
        if (!HostQueryReadbackEnabled() || size == 0 || !IsRegionGpuModified(addr, size)) {
            return false;
        }
        bool needs_sync = false;
        const auto publish = [&] {
            if constexpr (requires { impl->runtime.HostQueryWaitTick(DAddr{}); }) {
                if (impl->runtime.MergeHostQueryWaits()) {
                    bool ready = true;
                    u64 tick = 0;
                    IterateCache<false>(addr, size, [&](QueryLocation location) {
                        auto* query = impl->ObtainQuery(location);
                        if (!query) {
                            ready = false;
                            return;
                        }
                        const size_t value_size =
                            True(query->flags & QueryFlagBits::HasTimestamp) ? 8 : 4;
                        if (location.stream_id.Value() !=
                                static_cast<u32>(QueryType::ZPassPixelCount64) ||
                            True(query->flags &
                                 (QueryFlagBits::IsInvalidated | QueryFlagBits::IsRewritten)) ||
                            (True(query->flags & QueryFlagBits::HasTimestamp) &&
                             addr + size > query->guest_address + value_size)) {
                            ready = false;
                            return;
                        }
                        if (False(query->flags & QueryFlagBits::IsHostSynced)) {
                            needs_sync = true;
                            ready = false;
                            return;
                        }
                        const auto query_tick =
                            impl->runtime.HostQueryWaitTick(query->guest_address);
                        if (query_tick) {
                            tick = (std::max)(tick, *query_tick);
                        } else {
                            ready = false;
                        }
                    });
                    if (!ready) {
                        return false;
                    }
                    impl->runtime.WaitHostQueryTick(tick);
                }
            }
            bool found = false;
            bool complete = true;
            IterateCache<false>(addr, size, [&](QueryLocation location) {
                found = true;
                auto* query = impl->ObtainQuery(location);
                if (!query) {
                    complete = false;
                    return;
                }
                const size_t value_size = True(query->flags & QueryFlagBits::HasTimestamp) ? 8 : 4;
                if (location.stream_id.Value() != static_cast<u32>(QueryType::ZPassPixelCount64) ||
                    True(query->flags & (QueryFlagBits::IsInvalidated | QueryFlagBits::IsRewritten)) ||
                    (True(query->flags & QueryFlagBits::HasTimestamp) &&
                     addr + size > query->guest_address + value_size)) {
                    complete = false;
                    return;
                }
                if (False(query->flags & QueryFlagBits::IsHostSynced)) {
                    needs_sync = true;
                    complete = false;
                    return;
                }
                auto* pointer = impl->device_memory.template GetPointer<u8>(query->guest_address);
                if (!impl->runtime.TryReadHostQuery(query->guest_address,
                                                   std::span<u8>{pointer, value_size})) {
                    complete = false;
                    return;
                }
                query->flags |= QueryFlagBits::IsHostReadPublished;
            });
            return found && complete;
        };
        if (publish()) {
            return true;
        }
        if (needs_sync) {
            NotifyWFI();
            return publish();
        }
        return false;
    }
    return false;
}

template <typename Traits>
void QueryCacheBase<Traits>::RequestGuestHostSync() {
    impl->rasterizer.ReleaseFences();
}

}
