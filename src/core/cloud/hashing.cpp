// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <memory>

#include <openssl/evp.h>

#include "core/cloud/hashing.h"

namespace Core::Cloud {

namespace {
struct CtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const {
        EVP_MD_CTX_free(ctx);
    }
};

using Ctx = std::unique_ptr<EVP_MD_CTX, CtxDeleter>;

[[nodiscard]] Ctx MakeCtx() {
    Ctx ctx{EVP_MD_CTX_new()};
    if (ctx && EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        ctx.reset();
    }
    return ctx;
}

[[nodiscard]] bool Finish(EVP_MD_CTX* ctx, Digest& out) {
    unsigned int length = 0;
    return EVP_DigestFinal_ex(ctx, out.data(), &length) == 1 && length == out.size();
}
}

Digest HashBytes(std::span<const u8> data) {
    Digest out{};
    if (const Ctx ctx = MakeCtx(); ctx) {
        EVP_DigestUpdate(ctx.get(), data.data(), data.size());
        if (!Finish(ctx.get(), out)) {
            out = {};
        }
    }
    return out;
}

std::optional<Digest> HashFile(const std::filesystem::path& path) {
#ifdef _WIN32
    FILE* file = _wfopen(path.c_str(), L"rb");
#else
    FILE* file = std::fopen(path.c_str(), "rb");
#endif
    if (file == nullptr) {
        return std::nullopt;
    }
    const auto close_file = [file] {
        std::fclose(file);
    };

    const Ctx ctx = MakeCtx();
    if (!ctx) {
        close_file();
        return std::nullopt;
    }

    std::array<u8, 64 * 1024> buffer{};
    bool ok = true;
    while (true) {
        const size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
        if (read > 0) {
            EVP_DigestUpdate(ctx.get(), buffer.data(), read);
        }
        if (read != buffer.size()) {
            ok = std::feof(file) != 0;
            break;
        }
    }

    Digest out{};
    ok = ok && Finish(ctx.get(), out);
    close_file();
    if (!ok) {
        return std::nullopt;
    }
    return out;
}

std::string DigestToString(const Digest& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const u8 byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0xF]);
    }
    return out;
}

}
