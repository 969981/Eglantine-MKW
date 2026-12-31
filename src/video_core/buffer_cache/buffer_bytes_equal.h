// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "common/common_types.h"
#include "common/cpu_features.h"
#include "common/fast_copy.h"

#if defined(ARCHITECTURE_x86_64)
#include <immintrin.h>
#endif

namespace VideoCommon {

#if defined(ARCHITECTURE_x86_64)
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
__attribute__((target("avx2"), noinline))
#endif
inline bool BufferBytesEqualAvx2(const u8* left, const u8* right, size_t size) noexcept {
    while (size >= 128) {
        const auto diff0 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right)));
        const auto diff1 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 32)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 32)));
        const auto diff2 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 64)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 64)));
        const auto diff3 = _mm256_xor_si256(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + 96)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + 96)));
        const auto diff = _mm256_or_si256(_mm256_or_si256(diff0, diff1),
                                        _mm256_or_si256(diff2, diff3));
        if (!_mm256_testz_si256(diff, diff)) {
            return false;
        }
        left += 128;
        right += 128;
        size -= 128;
    }
    return size == 0 || std::memcmp(left, right, size) == 0;
}
#endif

#if defined(ARCHITECTURE_x86_64)
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
__attribute__((target("avx512f"), noinline))
#endif
inline bool BufferBytesEqualAvx512(const u8* left, const u8* right, size_t size) noexcept {
    while (size >= 256) {
        const auto diff0 = _mm512_xor_si512(
            _mm512_loadu_si512(left), _mm512_loadu_si512(right));
        const auto diff1 = _mm512_xor_si512(
            _mm512_loadu_si512(left + 64), _mm512_loadu_si512(right + 64));
        const auto diff2 = _mm512_xor_si512(
            _mm512_loadu_si512(left + 128), _mm512_loadu_si512(right + 128));
        const auto diff3 = _mm512_xor_si512(
            _mm512_loadu_si512(left + 192), _mm512_loadu_si512(right + 192));
        const auto diff = _mm512_or_si512(_mm512_or_si512(diff0, diff1),
                                         _mm512_or_si512(diff2, diff3));
        if (_mm512_test_epi64_mask(diff, diff) != 0) {
            return false;
        }
        left += 256;
        right += 256;
        size -= 256;
    }
    return size == 0 || std::memcmp(left, right, size) == 0;
}
#endif

// Ported from https://github.com/zortos293/Lichii/commit/cc549b0d156df1987e412c631d909cffb4c7b6ce
[[nodiscard]] inline u64 BufferHashBytesScalar(const u8* data, size_t len) noexcept {
    size_t off = 0;
    u64 h0 = 0x9E3779B97F4A7C15ULL ^ len;
    u64 h1 = 0xBF58476D1CE4E5B9ULL;
    for (; off + 8 <= len; off += 8) {
        u64 v;
        std::memcpy(&v, data + off, 8);
        h0 = (h0 ^ v) * 0x9E3779B97F4A7C15ULL;
    }
    for (; off < len; ++off) {
        h1 = (h1 ^ data[off]) * 0xBF58476D1CE4E5B9ULL;
    }
    u64 h = h0 ^ (h1 * 0xBF58476D1CE4E5B9ULL);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    return h ^ (h >> 31);
}

#if defined(ARCHITECTURE_x86_64)
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
__attribute__((target("avx2"), noinline))
#endif
inline u64 BufferHashBytesAvx2(const u8* data, size_t len) noexcept {
    size_t off = 0;
    __m256i v0 = _mm256_set1_epi64x(static_cast<long long>(0x9E3779B97F4A7C15ULL ^ len));
    __m256i v1 = _mm256_set1_epi64x(static_cast<long long>(0xBF58476D1CE4E5B9ULL));
    __m256i v2 = _mm256_set1_epi64x(static_cast<long long>(0x94D049BB133111EBULL));
    __m256i v3 = _mm256_set1_epi64x(static_cast<long long>(0xD6E8FEB86659FD93ULL));
    for (; off + 128 <= len; off += 128) {
        const __m256i d0 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off));
        const __m256i d1 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 32));
        const __m256i d2 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 64));
        const __m256i d3 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 96));
        v0 = _mm256_add_epi64(_mm256_xor_si256(v0, d0), _mm256_slli_epi64(v0, 1));
        v1 = _mm256_add_epi64(_mm256_xor_si256(v1, d1), _mm256_slli_epi64(v1, 1));
        v2 = _mm256_add_epi64(_mm256_xor_si256(v2, d2), _mm256_slli_epi64(v2, 1));
        v3 = _mm256_add_epi64(_mm256_xor_si256(v3, d3), _mm256_slli_epi64(v3, 1));
    }
    const __m256i acc =
        _mm256_xor_si256(_mm256_add_epi64(v0, v1), _mm256_add_epi64(v2, v3));
    alignas(32) u64 lanes[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
    u64 h0 = lanes[0] ^ (lanes[1] * 0x9E3779B97F4A7C15ULL);
    u64 h1 = lanes[2] ^ (lanes[3] * 0xBF58476D1CE4E5B9ULL);
    for (; off + 8 <= len; off += 8) {
        u64 v;
        std::memcpy(&v, data + off, 8);
        h0 = (h0 ^ v) * 0x9E3779B97F4A7C15ULL;
    }
    for (; off < len; ++off) {
        h1 = (h1 ^ data[off]) * 0xBF58476D1CE4E5B9ULL;
    }
    u64 h = h0 ^ (h1 * 0xBF58476D1CE4E5B9ULL);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    return h ^ (h >> 31);
}
#endif

[[nodiscard]] inline u64 BufferHashBytes(const u8* data, size_t len) noexcept {
#if defined(ARCHITECTURE_x86_64)
    if (Common::g_cpu_caps.avx2 && len >= 128) {
        return BufferHashBytesAvx2(data, len);
    }
#endif
    return BufferHashBytesScalar(data, len);
}

[[nodiscard]] inline bool BufferBytesEqual(const u8* left, const u8* right, size_t size) noexcept {
#if defined(ARCHITECTURE_x86_64)
    if (Common::g_cpu_caps.avx512f && size >= 256) {
        return BufferBytesEqualAvx512(left, right, size);
    }
    if (Common::g_cpu_caps.avx2 && size >= 128) {
        return BufferBytesEqualAvx2(left, right, size);
    }
#endif
    if (size <= 16) {
        return Common::EqualBytes(left, right, size);
    }
    return std::memcmp(left, right, size) == 0;
}

}
