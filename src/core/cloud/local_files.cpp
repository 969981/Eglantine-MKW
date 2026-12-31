// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/local_files.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Core::Cloud {

namespace fs = std::filesystem;

namespace {
constexpr u64 MaxReadSize = 4ULL * 1024 * 1024 * 1024;
constexpr std::string_view TempSuffix = ".eglantine-tmp";

std::atomic<u64> temp_counter{0};

FILE* OpenBinary(const fs::path& path, const char* mode) {
#ifdef _WIN32

    wchar_t wide_mode[8]{};
    for (size_t i = 0; i + 1 < sizeof(wide_mode) / sizeof(wide_mode[0]) && mode[i] != '\0'; ++i) {
        wide_mode[i] = static_cast<wchar_t>(static_cast<unsigned char>(mode[i]));
    }
    return _wfopen(path.c_str(), wide_mode);
#else
    return std::fopen(path.c_str(), mode);
#endif
}
}

bool IsLocalTempName(std::string_view name) {
    return name.size() > TempSuffix.size() &&
           name.substr(name.size() - TempSuffix.size()) == TempSuffix;
}

std::optional<std::vector<u8>> ReadLocalFile(const fs::path& path) {
    std::error_code ec;
    const u64 size = fs::file_size(path, ec);
    if (ec || size > MaxReadSize) {
        return std::nullopt;
    }

    FILE* file = OpenBinary(path, "rb");
    if (file == nullptr) {
        return std::nullopt;
    }
    std::vector<u8> out(static_cast<size_t>(size));
    const size_t read = out.empty() ? 0 : std::fread(out.data(), 1, out.size(), file);
    std::fclose(file);
    if (read != out.size()) {
        return std::nullopt;
    }
    return out;
}

bool WriteLocalFileAtomically(const fs::path& path, std::span<const u8> data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }

    const std::string suffix =
        std::to_string(static_cast<unsigned long long>(temp_counter.fetch_add(1)));
    const fs::path temp = path.parent_path() / (path.filename().string() + "." + suffix +
                                                std::string{TempSuffix});

    FILE* file = OpenBinary(temp, "wb");
    if (file == nullptr) {
        return false;
    }
    const size_t written = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);

    if (written != data.size()) {
        fs::remove(temp, ec);
        return false;
    }

#ifdef _WIN32
    if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == 0) {
        fs::remove(temp, ec);
        return false;
    }
#else
    if (::rename(temp.c_str(), path.c_str()) != 0) {
        fs::remove(temp, ec);
        return false;
    }
#endif
    return true;
}

}
