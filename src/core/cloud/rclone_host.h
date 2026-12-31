// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <string>

#include "core/cloud/host.h"

namespace Core::Cloud {

struct RcloneConfig {

    std::string remote{};
    std::filesystem::path executable{"rclone"};

    std::filesystem::path config_file{};
};












class RcloneHost final : public Host {
public:
    explicit RcloneHost(RcloneConfig config);

    std::string Name() const override;

    Status Stat(std::string_view path, Entry& out) const override;
    Status List(std::string_view prefix, std::vector<Entry>& out) const override;
    Status Download(std::string_view path, std::vector<u8>& out,
                    Entry* meta = nullptr) const override;
    Status Upload(std::string_view path, std::span<const u8> data,
                  const Precondition& precondition = {}, Entry* out = nullptr) override;
    Status Delete(std::string_view path) override;

private:
    Status RunCommand(const std::vector<std::string>& arguments, std::string& output) const;
    [[nodiscard]] std::string RemotePath(std::string_view path) const;

    RcloneConfig config;
};

}
