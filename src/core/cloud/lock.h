// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "core/cloud/host.h"

namespace Core::Cloud {


struct Claim {
    std::string device_id;

    std::string device_name;
    std::string nickname;
    std::string profile_id;


    u64 seq{};


    u64 heartbeat{};
};






class Lock {
public:
    enum class State {
        Granted,
        Denied,
        Failed,
    };

    struct Result {
        State state{State::Failed};
        Claim holder{};
        std::string message;
    };

    Lock(Host& host, std::string profile_id, std::string device_id, std::string nickname,
         std::string device_name);






    [[nodiscard]] Result Acquire(std::chrono::milliseconds settle = std::chrono::seconds{3},
                                 std::chrono::milliseconds stale = std::chrono::seconds{60});


    [[nodiscard]] Result Heartbeat();


    void Release();

    [[nodiscard]] bool Held() const {
        return held;
    }
    [[nodiscard]] const Claim& Own() const {
        return own;
    }

    [[nodiscard]] static std::string ClaimPath(std::string_view device_id);

private:
    [[nodiscard]] static std::optional<Claim> ReadClaim(Host& host, const Entry& entry);
    [[nodiscard]] Result DeniedBy(const std::vector<Claim>& claims) const;
    [[nodiscard]] bool IsMineAhead(const Claim& other) const;
    [[nodiscard]] Status WriteClaim(u64 seq, u64 heartbeat) const;

    Host& host;
    std::string profile_id;
    std::string device_id;
    std::string nickname;
    std::string device_name;
    Claim own{};
    bool held{};
};

}
