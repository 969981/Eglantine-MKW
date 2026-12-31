// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <vector>

#include "common/cpu_features.h"
#include "video_core/buffer_cache/buffer_bytes_equal.h"

TEST_CASE("BufferHashBytes is deterministic and detects byte changes",
          "[video_core][buffer_hash]") {
    for (const size_t size : {size_t{0}, size_t{1}, size_t{7}, size_t{8}, size_t{64}, size_t{127},
                              size_t{128}, size_t{129}, size_t{256}, size_t{1024}}) {
        CAPTURE(size);
        std::vector<u8> data(size);
        for (size_t i = 0; i < size; ++i) {
            data[i] = static_cast<u8>((i * 37 + 11) & 0xff);
        }
        const u64 hash = VideoCommon::BufferHashBytes(data.data(), data.size());
        CHECK(hash == VideoCommon::BufferHashBytes(data.data(), data.size()));
        if (size < 128) {
            CHECK(hash == VideoCommon::BufferHashBytesScalar(data.data(), data.size()));
        }
#if defined(ARCHITECTURE_x86_64)
        if (Common::g_cpu_caps.avx2 && size >= 128) {
            CHECK(hash == VideoCommon::BufferHashBytesAvx2(data.data(), data.size()));
        }
#endif
        if (!data.empty()) {
            data[data.size() / 2] ^= 0x40;
            CHECK(hash != VideoCommon::BufferHashBytes(data.data(), data.size()));
        }
    }
}
