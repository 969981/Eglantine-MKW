// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "core/cloud/host.h"
#include "core/cloud/provider.h"

namespace Core::Cloud {





class SftpHost final : public Host {
public:
    ~SftpHost() override;



    [[nodiscard]] static std::unique_ptr<SftpHost> Connect(
        const ProviderConfig& config, const std::filesystem::path& known_hosts, std::string& error);

    std::string Name() const override;

    Status Stat(std::string_view path, Entry& out) const override;
    Status List(std::string_view prefix, std::vector<Entry>& out) const override;
    Status Download(std::string_view path, std::vector<u8>& out,
                    Entry* meta = nullptr) const override;
    Status Upload(std::string_view path, std::span<const u8> data,
                  const Precondition& precondition = {}, Entry* out = nullptr) override;
    Status Delete(std::string_view path) override;

private:
    SftpHost() = default;

    [[nodiscard]] std::string FullPath(std::string_view path) const;
    [[nodiscard]] Status EnsureParentDirectory(std::string_view path) const;
    [[nodiscard]] Status LastError(const char* what) const;
    [[nodiscard]] Status Walk(const std::string& directory, const std::string& relative,
                              std::vector<Entry>& out) const;

    struct Impl;
    std::unique_ptr<Impl> impl;
    std::string base;
};

}
