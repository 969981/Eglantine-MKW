// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/lock.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <thread>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "core/cloud/host.h"

namespace Core::Cloud {

namespace {
using Json = nlohmann::json;
constexpr s64 ClaimFormatVersion = 1;
constexpr std::string_view ClaimsPrefix = "claims";
}

std::string Lock::ClaimPath(std::string_view device_id) {
    return fmt::format("{}/{}.json", ClaimsPrefix, device_id);
}

Lock::Lock(Host& host_, std::string profile_id_, std::string device_id_, std::string nickname_,
           std::string device_name_)
    : host{host_}, profile_id{std::move(profile_id_)}, device_id{std::move(device_id_)},
      nickname{std::move(nickname_)}, device_name{std::move(device_name_)} {}

std::optional<Claim> Lock::ReadClaim(Host& host, const Entry& entry) {
    const std::string_view name = entry.path;
    if (entry.is_dir || name.size() < 8 || name.substr(0, 7) != "claims/" ||
        name.substr(name.size() - 5) != ".json") {
        return std::nullopt;
    }

    std::vector<u8> data;
    if (const Status read = host.Download(entry.path, data); !read) {
        return std::nullopt;
    }

    const Json parsed =
        Json::parse(std::string_view{reinterpret_cast<const char*>(data.data()), data.size()},
                    nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        parsed.value("format_version", s64{0}) != ClaimFormatVersion) {
        return std::nullopt;
    }

    Claim claim{};
    claim.device_id = parsed.value("device_id", std::string{});
    claim.device_name = parsed.value("device_name", std::string{});
    claim.nickname = parsed.value("nickname", std::string{});
    claim.profile_id = parsed.value("profile_id", std::string{});
    claim.seq = parsed.value("seq", u64{0});
    claim.heartbeat = parsed.value("heartbeat", u64{0});
    if (claim.device_id.empty()) {
        return std::nullopt;
    }
    return claim;
}

bool Lock::IsMineAhead(const Claim& other) const {
    if (other.seq != own.seq) {
        return other.seq < own.seq;
    }
    return other.device_id < device_id;
}

Status Lock::WriteClaim(u64 seq, u64 heartbeat) const {
    const Json json{
        {"format_version", ClaimFormatVersion},
        {"device_id", device_id},
        {"device_name", device_name},
        {"nickname", nickname},
        {"profile_id", profile_id},
        {"seq", seq},
        {"heartbeat", heartbeat},
    };
    const std::string text = json.dump(2);

    Precondition absent{};
    absent.kind = Precondition::Kind::Absent;
    Status written = host.Upload(
        ClaimPath(device_id),
        std::span<const u8>{reinterpret_cast<const u8*>(text.data()), text.size()}, absent);
    if (written.error == Error::Unsupported || written.error == Error::PreconditionFailed) {

        written = host.Upload(ClaimPath(device_id),
                              std::span<const u8>{reinterpret_cast<const u8*>(text.data()),
                                                  text.size()});
    }
    return written;
}

Lock::Result Lock::DeniedBy(const std::vector<Claim>& claims) const {
    if (claims.empty()) {
        return {State::Denied, {}, "another device holds this profile"};
    }
    const Claim* holder = &claims.front();
    for (const Claim& claim : claims) {
        if (claim.seq < holder->seq || (claim.seq == holder->seq && claim.device_id < holder->device_id)) {
            holder = &claim;
        }
    }
    std::string who = holder->nickname.empty() ? holder->device_id : holder->nickname;
    if (!holder->device_name.empty() && holder->device_name != who) {
        who += fmt::format(" ({})", holder->device_name);
    }
    return {State::Denied, *holder, fmt::format("{} is playing this profile", who)};
}

Lock::Result Lock::Acquire(std::chrono::milliseconds settle, std::chrono::milliseconds stale) {
    if (held) {
        return {State::Granted, own, {}};
    }


    u64 max_seq = 0;
    std::vector<Entry> entries;
    if (const Status listed = host.List(ClaimsPrefix, entries); listed) {
        for (const Entry& entry : entries) {
            if (const auto claim = ReadClaim(host, entry); claim && claim->device_id != device_id) {
                max_seq = std::max(max_seq, claim->seq);
            }
        }
    }

    own = Claim{};
    own.device_id = device_id;
    own.device_name = device_name;
    own.nickname = nickname;
    own.profile_id = profile_id;
    own.seq = max_seq + 1;
    own.heartbeat = 0;

    if (const Status written = WriteClaim(own.seq, own.heartbeat); !written) {
        return {State::Failed, {}, written.message};
    }


    std::this_thread::sleep_for(settle);

    const auto start = std::chrono::steady_clock::now();
    const auto poll = std::max(std::chrono::milliseconds{50}, stale / 10);
    const auto give_up = stale * 2 + settle * 4;


    std::map<std::string, std::pair<u64, std::chrono::steady_clock::time_point>> seen;

    const auto fail = [this](std::string message) {
        held = false;
        host.Delete(ClaimPath(device_id));
        return Result{State::Failed, {}, std::move(message)};
    };

    while (true) {
        const auto now = std::chrono::steady_clock::now();

        std::vector<Claim> claims;
        std::vector<Entry> listing;
        const Status listed = host.List(ClaimsPrefix, listing);
        if (!listed) {

            if (now - start > give_up) {
                return fail(listed.message);
            }
            std::this_thread::sleep_for(poll);
            continue;
        }
        for (const Entry& entry : listing) {
            if (auto claim = ReadClaim(host, entry); claim && claim->profile_id == profile_id) {
                claims.push_back(std::move(*claim));
            }
        }

        bool mine_present = false;
        for (const Claim& claim : claims) {
            if (claim.device_id == device_id && claim.seq == own.seq) {
                mine_present = true;
            }
        }
        if (!mine_present) {
            held = false;
            return {State::Failed, {}, "our claim disappeared from the host"};
        }


        bool alive_ahead = false;
        for (const Claim& claim : claims) {
            if (claim.device_id == device_id) {
                continue;
            }
            const auto it = seen.find(claim.device_id);
            if (it == seen.end()) {
                seen.emplace(claim.device_id, std::pair{claim.heartbeat, now});
            } else if (it->second.first != claim.heartbeat) {
                it->second = {claim.heartbeat, now};
                if (IsMineAhead(claim)) {
                    alive_ahead = true;
                }
            }
        }

        std::vector<Claim> ahead;
        for (const Claim& claim : claims) {
            if (claim.device_id != device_id && IsMineAhead(claim)) {
                ahead.push_back(claim);
            }
        }

        if (ahead.empty()) {
            held = true;
            return {State::Granted, own, {}};
        }
        if (alive_ahead) {
            const Result result = DeniedBy(ahead);
            host.Delete(ClaimPath(device_id));
            return result;
        }

        bool all_stale = true;
        for (const Claim& claim : ahead) {
            const auto it = seen.find(claim.device_id);
            if (it == seen.end() || now - it->second.second < stale) {
                all_stale = false;
                break;
            }
        }
        if (all_stale) {
            held = true;
            return {State::Granted, own, {}};
        }

        if (now - start > give_up) {
            return fail("gave up waiting for the other device");
        }
        std::this_thread::sleep_for(poll);
    }
}

Lock::Result Lock::Heartbeat() {
    if (!held) {
        return {State::Failed, {}, "not holding this profile"};
    }

    std::vector<u8> data;
    if (const Status read = host.Download(ClaimPath(device_id), data); !read) {
        held = false;
        return {State::Failed, own, "the claim is gone; another device may have taken the profile"};
    }

    const Json parsed =
        Json::parse(std::string_view{reinterpret_cast<const char*>(data.data()), data.size()},
                    nullptr, false);
    if (parsed.is_discarded() || parsed.value("device_id", std::string{}) != device_id ||
        parsed.value("seq", u64{0}) != own.seq) {
        held = false;
        return {State::Failed, own, "another device took this profile"};
    }

    own.heartbeat = parsed.value("heartbeat", u64{0}) + 1;
    if (const Status written = WriteClaim(own.seq, own.heartbeat); !written) {
        held = false;
        return {State::Failed, own, written.message};
    }
    return {State::Granted, own, {}};
}

void Lock::Release() {
    if (!held) {
        return;
    }

    std::vector<u8> data;
    if (host.Download(ClaimPath(device_id), data)) {
        const Json parsed =
            Json::parse(std::string_view{reinterpret_cast<const char*>(data.data()), data.size()},
                        nullptr, false);
        if (!parsed.is_discarded() && parsed.value("device_id", std::string{}) == device_id &&
            parsed.value("seq", u64{0}) == own.seq) {
            host.Delete(ClaimPath(device_id));
        }
    }
    held = false;
}

}
