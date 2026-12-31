// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "core/cloud/host.h"
#include "core/cloud/provider.h"

namespace Core::Cloud {



struct OpenedHost {
    std::unique_ptr<Host> host;
    std::string base;
};



[[nodiscard]] Status OpenHost(const ProviderConfig& config,
                              const std::filesystem::path& known_hosts, OpenedHost& out,
                              std::string& error);


[[nodiscard]] bool ProviderIsAvailable(ProviderKind kind);

}
