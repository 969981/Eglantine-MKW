// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later


#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include "common/common_types.h"
#include "video_core/gpu_split.h"
#include "video_core/native_qmd.h"
#include "video_core/nx2.h"
#include "video_core/nx2_drain_check.h"

namespace VideoCommon {

class FrontQmdView {
public:
    using Descriptor = Tegra::NativeQmdScheduler::Descriptor;

    static FrontQmdView& Get() {
        static FrontQmdView view;
        return view;
    }

    void TakeOver(const Tegra::NativeQmdScheduler& back) {
        Count(g_acquire_stats.qmd_takeovers);
        scheduler.CopyStates(back);
        synced = true;
        ClearWaiting();
    }

    void MaybeTakeOver(const GpuSplit& split, const Tegra::NativeQmdScheduler& back) {
        if (!Current() && split.Ran(split.Position())) {
            TakeOver(back);
        }
    }
    void MaybeTakeOver(const GpuSplit& split) {
        MaybeTakeOver(split, back_table);
    }

    void Lose() {
        synced = false;
        inline_writes_count = 0;
        ClearWaiting();
        checks.clear();
    }

    void Reset() {
        Lose();
        scheduler.Clear();
        releases.clear();
        attempt_reads.clear();
        checked_reads.clear();
        uploads_count = 0;
    }

    [[nodiscard]] bool Synced() const {
        return synced;
    }

    [[nodiscard]] bool Current() const {
        return synced && waiting.empty();
    }

    static constexpr u64 MaxUploadBytes = 2048;

    void NoteUpload(const void* memory, GPUVAddr address, std::span<const u8> bytes, u64 position,
                    u64 prior) {
        if (bytes.empty() || bytes.size() > MaxUploadBytes) {
            return;
        }
        KeptUpload& kept = uploads[uploads_count % uploads.size()];
        ++uploads_count;
        kept.memory = memory;
        kept.address = address;
        kept.size = bytes.size();
        kept.position = position;
        kept.prior = prior;
        std::memcpy(kept.bytes.data(), bytes.data(), bytes.size());
    }

    void NoteInlineWrite(const GpuSplit& split, u64 device, const Descriptor& qmd) {
        InlineWrite& written = inline_writes[inline_writes_count % inline_writes.size()];
        ++inline_writes_count;
        written.device = device;
        written.position = split.Position();
        written.qmd = qmd;
        written.overwritten = false;
    }

    template <typename Memory>
    [[nodiscard]] bool ReadPatchedBytes(const GpuSplit& split, const Memory& memory,
                                        GPUVAddr address, void* out, size_t size) const {
        if (size == 0 || !memory.IsMapped(address, size)) {
            return false;
        }
        const auto device = memory.Device(address);
        if (!device || memory.GpuWritten(*device, size)) {
            return false;
        }
        const u64 target = memory.WritesTarget(split, address, size);
        if (split.Ran(target)) {
            memory.Read(address, out, size);
            return true;
        }
        const size_t count = (std::min)(uploads_count, uploads.size());
        for (size_t i = 1; i <= count; ++i) {
            const KeptUpload& kept = uploads[(uploads_count - i) % uploads.size()];
            if (split.Ran(kept.position)) {
                break;
            }
            if (kept.memory == memory.Id() && kept.position == target &&
                kept.address <= address && kept.address + kept.size >= address + size) {
                std::memcpy(out, kept.bytes.data() + (address - kept.address), size);
                return true;
            }
        }
        return false;
    }

    template <typename Memory, typename OnLaunch>
    bool Signal(GpuSplit& split, const Memory& memory, GPUVAddr address, u32 argument,
                const Descriptor* inline_qmd, OnLaunch&& on_launch) {
        const u64 position = split.Position();
        if (Nx2DrainCheck::g_enabled) {
            checks.emplace_back();
        }
        if (synced) {
            CatchUp(split, memory);
        }
        if (!synced) {
            Count(g_acquire_stats.qmd_unvalued);
            split.NoteUnnotedReleases();
            return false;
        }
        if (!waiting.empty()) {

            Wait(split, position, memory.Id(), address, argument, inline_qmd);
            return false;
        }
        const Outcome outcome =
            Attempt(split, memory, position, address, argument, inline_qmd, false, on_launch);
        if (outcome.valued) {
            Count(g_acquire_stats.qmd_valued);
            return outcome.all_placed;
        }
        if (outcome.retry_after) {
            retry_after = *outcome.retry_after;
            Wait(split, position, memory.Id(), address, argument, inline_qmd);
            return false;
        }
        LoseTable(outcome.loss);
        split.NoteUnnotedReleases();
        return false;
    }

    template <typename Memory>
    void Signal(GpuSplit& split, const Memory& memory, GPUVAddr address, u32 argument,
                const Descriptor* inline_qmd) {
        split.NoteCacheWrite();
        (void)Signal(split, memory, address, argument, inline_qmd,
                     [](const Descriptor&) { return true; });
    }

    struct Checks {
        std::vector<Nx2DrainCheck::QmdSignal> signals;
        std::shared_ptr<const Tegra::NativeQmdScheduler> table;
    };
    [[nodiscard]] std::optional<Checks> TakeChecks() {
        if (checks.empty()) {
            return std::nullopt;
        }
        Checks taken{std::move(checks), nullptr};
        checks.clear();
        if (Current()) {
            auto table =
                std::make_shared<Tegra::NativeQmdScheduler>(Tegra::NativeQmdScheduler::OwnTable{});
            table->CopyStates(scheduler);
            taken.table = std::move(table);
        }
        return taken;
    }

private:
    struct Release {
        GPUVAddr address;
        u32 payload;
        u32 flags;
    };

    struct InlineWrite {
        u64 device{};
        u64 position{};
        Descriptor qmd{};
        bool overwritten{};
    };

    struct WaitingSignal {
        u64 position;
        const void* memory;
        GPUVAddr address;
        u32 argument;
        bool has_inline;
        Descriptor inline_qmd;
    };

    struct KeptUpload {
        const void* memory{};
        GPUVAddr address{};
        u64 size{};
        u64 position{};
        u64 prior{};
        std::array<u8, MaxUploadBytes> bytes{};
    };

    struct Outcome {
        bool valued;
        std::optional<u64> retry_after;
        QmdLoss loss{};
        bool all_placed{true};
    };

    static constexpr size_t MaxWaiting = 4096;

    void Wait(GpuSplit& split, u64 position, const void* memory_id, GPUVAddr address, u32 argument,
              const Descriptor* inline_qmd) {
        split.NoteUnnotedReleases();
        if (waiting.size() >= MaxWaiting) {
            LoseTable(QmdLoss::TooMany);
            ClearWaiting();
            return;
        }
        Count(g_acquire_stats.qmd_waits);
        WaitingSignal& signal = waiting.emplace_back();
        signal.position = position;
        signal.memory = memory_id;
        signal.address = address;
        signal.argument = argument;
        signal.has_inline = inline_qmd != nullptr;
        if (inline_qmd != nullptr) {
            signal.inline_qmd = *inline_qmd;
        }
    }

    void ClearWaiting() {
        waiting.clear();
        late_reads.clear();
        retry_after = 0;
    }

    void LoseTable(QmdLoss loss) {
        synced = false;
        Count(g_acquire_stats.qmd_losses[static_cast<size_t>(loss)]);
    }

    template <typename Memory>
    void CatchUp(GpuSplit& split, const Memory& memory) {
        while (!waiting.empty()) {
            const WaitingSignal& first = waiting.front();
            if (first.memory != memory.Id() || !split.Ran(retry_after)) {
                return;
            }
            const Outcome outcome =
                Attempt(split, memory, first.position, first.address, first.argument,
                        first.has_inline ? &first.inline_qmd : nullptr, true,
                        [](const Descriptor&) { return true; });
            if (outcome.retry_after) {
                retry_after = *outcome.retry_after;
                return;
            }
            if (!outcome.valued) {
                LoseTable(outcome.loss);
                ClearWaiting();
                return;
            }
            Count(g_acquire_stats.qmd_late);
            waiting.pop_front();
            retry_after = 0;
        }

        late_reads.clear();
    }

    template <typename Memory, typename OnLaunch>
    Outcome Attempt(GpuSplit& split, const Memory& memory, u64 position, GPUVAddr address,
                    u32 argument, const Descriptor* inline_qmd, bool late, OnLaunch&& on_launch) {

        const u64 mapping_change = split.LastMappingChange();
        if (mapping_change > position) {
            return {false, std::nullopt, QmdLoss::Mappings};
        }
        if (!split.Ran(mapping_change)) {
            return {false, mapping_change};
        }
        releases.clear();
        attempt_reads.clear();
        checked_reads.clear();
        std::optional<Outcome> failure;
        const auto read = [&](u64 qmd_address, Descriptor& descriptor) {
            if (!memory.IsMapped(qmd_address, sizeof(descriptor))) {
                return false;
            }
            if (inline_qmd != nullptr && qmd_address == address) {
                descriptor = *inline_qmd;
            } else if (const auto unread =
                           ReadDescriptor(split, memory, qmd_address, position, descriptor)) {
                failure = unread;
                return false;
            }

            if (ReleasedInto(memory, qmd_address)) {
                failure = Outcome{false, std::nullopt, QmdLoss::ReleasedInto};
                return false;
            }
            attempt_reads.push_back(qmd_address);
            if (Nx2DrainCheck::g_enabled && !late) {
                checked_reads.push_back({qmd_address, descriptor});
            }
            return true;
        };
        const auto release = [&](u64 destination, u32 payload, u32 flags) {
            const bool four_words = (flags >> 30) == 0;
            if (!memory.IsMapped(destination, four_words ? 16 : sizeof(u32))) {
                return false;
            }
            releases.push_back({destination, payload, flags});
            return true;
        };
        scheduler.BeginAttempt();
        bool all_placed = true;
        scheduler.Signal(address, argument, read, release, [&](const Descriptor& qmd) {
            if (!late && !on_launch(qmd)) {
                all_placed = false;
            }
            return true;
        });
        if (!failure && late && ReleasesIntoLateReads(memory)) {
            failure = Outcome{false, std::nullopt, QmdLoss::ReleasedInto};
        }
        if (failure) {
            scheduler.RollbackAttempt();
            return *failure;
        }
        scheduler.CommitAttempt();
        if (late) {
            for (const u64 read_address : attempt_reads) {
                if (const auto device = memory.Device(read_address)) {
                    late_reads.insert(*device >> 8);
                }
            }
            for (const Release& done : releases) {
                memory.NoteWriteAt(split, done.address, (done.flags >> 30) == 0 ? 16 : 4, position);
            }
        } else {
            if (Nx2DrainCheck::g_enabled && !checks.empty()) {
                checks.back().valued = true;
                checks.back().reads = std::move(checked_reads);
            }
            for (const Release& noted : releases) {
                NoteRelease(split, memory, noted.address, noted.payload, noted.flags);
            }
        }
        return {true, std::nullopt, QmdLoss::Mappings, all_placed};
    }

    static constexpr u64 ReleaseBytes = 16;

    template <typename Memory, typename Func>
    [[nodiscard]] static bool AnyReleasedPiece(const Memory& memory, GPUVAddr address,
                                               Func&& func) {
        constexpr GPUVAddr PageSize = 0x1000;
        const GPUVAddr end = address + ReleaseBytes;
        for (GPUVAddr begin = address; begin < end;) {
            const GPUVAddr piece_end = (std::min)((begin & ~(PageSize - 1)) + PageSize, end);
            const auto device = memory.Device(begin);
            if (device && func(*device, piece_end - begin)) {
                return true;
            }
            begin = piece_end;
        }
        return false;
    }

    template <typename Memory>
    [[nodiscard]] bool ReleasedInto(const Memory& memory, GPUVAddr qmd_address) const {
        if (releases.empty()) {
            return false;
        }
        const auto qmd = memory.Device(qmd_address);
        if (!qmd) {
            return false;
        }
        const u64 qmd_end = *qmd + sizeof(Descriptor);
        for (const Release& release : releases) {
            if (AnyReleasedPiece(memory, release.address, [&](u64 device, u64 size) {
                    return device < qmd_end && *qmd < device + size;
                })) {
                return true;
            }
        }
        return false;
    }

    template <typename Memory>
    [[nodiscard]] bool ReleasesIntoLateReads(const Memory& memory) const {
        for (const u64 read_address : attempt_reads) {
            if (ReleasedInto(memory, read_address)) {
                return true;
            }
        }
        for (const Release& done : releases) {
            if (AnyReleasedPiece(memory, done.address, [this](u64 device, u64 size) {
                    return late_reads.contains(device >> 8) ||
                           late_reads.contains((device + size - 1) >> 8);
                })) {
                return true;
            }
        }
        return false;
    }

    template <typename Memory>
    [[nodiscard]] std::optional<Outcome> ReadDescriptor(const GpuSplit& split, const Memory& memory,
                                                        GPUVAddr qmd_address, u64 position,
                                                        Descriptor& descriptor) const {
        const auto device = memory.Device(qmd_address);

        if (!device || memory.GpuWritten(*device, sizeof(descriptor))) {
            return Outcome{false, std::nullopt, QmdLoss::Unreadable};
        }

        const u64 target = memory.WritesTarget(split, qmd_address, sizeof(descriptor));
        if (target > position) {

            return Outcome{false, std::nullopt, QmdLoss::WrittenAfter};
        }
        if (split.Ran(target)) {

            memory.Read(qmd_address, descriptor.data(), sizeof(descriptor));
            return std::nullopt;
        }
        if (const InlineWrite* written = QueuedInlineWrite(split, *device);
            written != nullptr && written->position == target) {
            descriptor = written->qmd;
            Count(g_acquire_stats.qmd_inline_reads);
            return std::nullopt;
        }

        if (ReadPatched(split, memory, qmd_address, target, descriptor)) {
            Count(g_acquire_stats.qmd_patched_reads);
            return std::nullopt;
        }
        return Outcome{false, target};
    }

    template <typename Memory>
    [[nodiscard]] bool ReadPatched(const GpuSplit& split, const Memory& memory,
                                   GPUVAddr qmd_address, u64 target, Descriptor& descriptor) const {
        const GPUVAddr qmd_end = qmd_address + sizeof(Descriptor);
        std::array<const KeptUpload*, 8> chain{};
        size_t count = 0;
        bool covered = false;
        for (u64 last = target; count < chain.size();) {
            const KeptUpload* upload = PartUpload(split, memory.Id(), qmd_address, last);
            if (upload == nullptr) {
                return false;
            }
            chain[count++] = upload;
            covered = upload->address <= qmd_address && upload->address + upload->size >= qmd_end;
            if (covered || split.Ran(upload->prior)) {
                break;
            }
            last = upload->prior;
        }
        if (count == 0 || !(covered || split.Ran(chain[count - 1]->prior))) {
            return false;
        }
        if (!covered) {
            memory.Read(qmd_address, descriptor.data(), sizeof(descriptor));
        }
        auto* const bytes = reinterpret_cast<u8*>(descriptor.data());
        for (size_t i = count; i-- > 0;) {
            const KeptUpload& upload = *chain[i];
            const GPUVAddr begin = (std::max)(upload.address, qmd_address);
            const GPUVAddr end = (std::min<GPUVAddr>)(upload.address + upload.size, qmd_end);
            std::memcpy(bytes + (begin - qmd_address),
                        upload.bytes.data() + (begin - upload.address), end - begin);
        }
        return true;
    }

    [[nodiscard]] const KeptUpload* PartUpload(const GpuSplit& split, const void* memory,
                                               GPUVAddr qmd_address, u64 target) const {
        const size_t count = (std::min)(uploads_count, uploads.size());
        for (size_t i = 1; i <= count; ++i) {
            const KeptUpload& kept = uploads[(uploads_count - i) % uploads.size()];
            if (split.Ran(kept.position)) {
                break;
            }
            if (kept.memory == memory && kept.position == target &&
                kept.address < qmd_address + sizeof(Descriptor) &&
                qmd_address < kept.address + kept.size) {
                return &kept;
            }
        }
        return nullptr;
    }

    [[nodiscard]] const InlineWrite* QueuedInlineWrite(const GpuSplit& split, u64 device) const {
        const size_t count = (std::min)(inline_writes_count, inline_writes.size());
        for (size_t i = 1; i <= count; ++i) {
            const InlineWrite& written =
                inline_writes[(inline_writes_count - i) % inline_writes.size()];
            if (split.Ran(written.position)) {
                break;
            }
            if (written.device == device) {
                return written.overwritten ? nullptr : &written;
            }
        }
        return nullptr;
    }

    template <typename Memory>
    void NoteRelease(GpuSplit& split, const Memory& memory, GPUVAddr address, u32 payload,
                     u32 flags) {
        const bool four_words = (flags >> 30) == 0;
        const bool reduction = (flags & (1U << 26)) != 0;
        const bool maximum = !reduction && !four_words && (flags & (1U << 19)) != 0;
        const u64 size = four_words ? 16 : sizeof(u32);
        const auto device = memory.Device(address);

        const auto landing =
            reduction || maximum ? GpuSplit::FenceLanding() : GpuSplit::Landing::Fenced;

        Base base{0, QmdBase::Unknown};
        if (device && (reduction || maximum)) {
            base = WordAt(split, memory, address, *device, landing == GpuSplit::Landing::Fenced);
        }
        memory.NoteSemaphoreRelease(split, address, size);
        if (!device) {
            return;
        }

        for (size_t i = 1; i <= (std::min)(inline_writes_count, inline_writes.size()); ++i) {
            InlineWrite& written = inline_writes[(inline_writes_count - i) % inline_writes.size()];
            if (written.position != split.Position()) {
                break;
            }
            if (written.device < *device + size && *device < written.device + sizeof(Descriptor)) {
                written.overwritten = true;
            }
        }
        const auto note = [&](u64 word, u32 value, bool known, bool at_least) {
            split.NoteSemaphoreWrite(word, value, known, at_least, landing);
            if (Nx2DrainCheck::g_enabled && !checks.empty()) {
                checks.back().releases.push_back({word, value, known, at_least});
            }
        };
        if (reduction) {
            Count(g_acquire_stats.qmd_reduction_bases[static_cast<size_t>(base.kind)]);
            const u32 op = (flags >> 20) & 7;
            const bool is_signed = ((flags >> 24) & 1) != 0;

            const bool keeps_bound = !is_signed && (op == 1 || op == 2);
            if (base.Exact() || (keeps_bound && base.kind == QmdBase::LowerBound)) {
                note(*device, Tegra::ReduceSemaphore(op, is_signed, base.value, payload), true,
                     !base.Exact());
            } else {
                note(*device, 0, false, false);
            }
        } else if (four_words) {

            note(*device, payload, true, false);
            note(*device + 4, 0, true, false);
            split.NoteUnknownWrites(*device + 8, 8, landing);
        } else if (maximum) {

            const bool bound = base.Exact() || base.kind == QmdBase::LowerBound;
            note(*device, bound ? (std::max)(base.value, payload) : payload, true, !base.Exact());
        } else {
            note(*device, payload, true, false);
        }
    }

    struct Base {
        u32 value;
        QmdBase kind;

        [[nodiscard]] bool Exact() const {
            return kind == QmdBase::ExactNote || kind == QmdBase::ExactMemory;
        }
    };

    template <typename Memory>
    [[nodiscard]] Base WordAt(const GpuSplit& split, const Memory& memory, GPUVAddr address,
                              u64 device, bool fenced) const {

        if (memory.InSyncpointShim(address, sizeof(u32))) {
            return {0, QmdBase::Diverted};
        }
        const u64 target = memory.OtherWritesTarget(split, address);
        const auto queued = split.QueuedSemaphoreWriteAt(device);

        if (queued && !(queued->fenced && split.Ran(queued->position))) {
            if (queued->known && queued->position >= target && (!queued->fenced || fenced)) {
                return {queued->payload,
                        queued->at_least ? QmdBase::LowerBound : QmdBase::ExactNote};
            }
            return {0, QmdBase::Unknown};
        }
        if (memory.GpuWritten(device, sizeof(u32)) || !split.Ran(target)) {
            return {0, QmdBase::Unknown};
        }
        const bool exact = !queued && split.UnnotedReleasesLanded();
        const u32 word = memory.ReadWord(address);

        const u32 bound = queued && queued->known ? (std::min)(word, queued->payload) : word;
        return {bound, exact ? QmdBase::ExactMemory : QmdBase::LowerBound};
    }

    Tegra::NativeQmdScheduler scheduler{Tegra::NativeQmdScheduler::OwnTable{}};

    Tegra::NativeQmdScheduler back_table;
    std::vector<Release> releases;
    std::vector<u64> attempt_reads;

    std::vector<Nx2DrainCheck::QmdRead> checked_reads;
    std::vector<Nx2DrainCheck::QmdSignal> checks;
    bool synced{};

    std::deque<WaitingSignal> waiting;
    u64 retry_after{};
    std::unordered_set<u64> late_reads;

    std::array<InlineWrite, 256> inline_writes{};
    size_t inline_writes_count{};

    std::array<KeptUpload, 128> uploads{};
    size_t uploads_count{};
};

}
