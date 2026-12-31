// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Adapted from https://github.com/zortos293/Lichii/blob/main/src/video_core/front_sleep.h

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {

class FrontSleep {
public:
    static constexpr u64 Lead = 128;

    struct For {
        u64 target;
        bool idle;
        bool on_engine;
    };

    template <typename Over>
    void Sleep(For wait, Over&& over) {
        target.store(Pack(wait), std::memory_order_seq_cst);
        waiting.store(true, std::memory_order_seq_cst);
        const u32 seen = wake.load(std::memory_order_seq_cst);
        if (!over(wait)) {
            wake.wait(seen, std::memory_order_seq_cst);
        }
        waiting.store(false, std::memory_order_relaxed);
    }

    template <typename Due>
    bool Notify(Due&& due) {
        if (!waiting.load(std::memory_order_seq_cst)) {
            return false;
        }
        if (!due(Unpack(target.load(std::memory_order_seq_cst)))) {
            return false;
        }
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
        return true;
    }

    void WakeAll() {
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_all();
    }

    void Reset() {
        waiting.store(false, std::memory_order_relaxed);
    }

    [[nodiscard]] bool Waiting() const {
        return waiting.load(std::memory_order_seq_cst);
    }

private:
    [[nodiscard]] static constexpr u64 Pack(const For& wait) {
        return wait.target << 2 | (wait.idle ? 2 : 0) | (wait.on_engine ? 1 : 0);
    }
    [[nodiscard]] static constexpr For Unpack(u64 packed) {
        return {packed >> 2, (packed & 2) != 0, (packed & 1) != 0};
    }

    std::atomic<bool> waiting{};
    std::atomic<u32> wake{};
    std::atomic<u64> target{};
};

}
