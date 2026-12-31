// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/cloud/host.h"
#include "core/cloud/provider.h"

namespace Core::Cloud {

class WebdavHost final : public Host {
public:
    ~WebdavHost() override;

    [[nodiscard]] static std::unique_ptr<WebdavHost> Create(const ProviderConfig& config,
                                                            std::string& error);

    std::string Name() const override;

    Status Stat(std::string_view path, Entry& out) const override;
    Status List(std::string_view prefix, std::vector<Entry>& out) const override;
    Status Download(std::string_view path, std::vector<u8>& out,
                    Entry* meta = nullptr) const override;
    Status Upload(std::string_view path, std::span<const u8> data,
                  const Precondition& precondition = {}, Entry* out = nullptr) override;
    Status Delete(std::string_view path) override;

private:
    struct Impl;
    explicit WebdavHost(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl;
};

}
