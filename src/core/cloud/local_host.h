// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include "core/cloud/host.h"

namespace Core::Cloud {





class LocalHost final : public Host {
public:
    explicit LocalHost(std::filesystem::path root);

    std::string Name() const override;
    bool SupportsPreconditions() const noexcept override {
        return true;
    }

    Status Stat(std::string_view path, Entry& out) const override;
    Status List(std::string_view prefix, std::vector<Entry>& out) const override;
    Status Download(std::string_view path, std::vector<u8>& out,
                    Entry* meta = nullptr) const override;
    Status Upload(std::string_view path, std::span<const u8> data,
                  const Precondition& precondition = {}, Entry* out = nullptr) override;
    Status Delete(std::string_view path) override;

private:
    std::filesystem::path Map(std::string_view path) const;

    std::filesystem::path root;
};

}
