// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <functional>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "network/network.h"
#include "network/room.h"
#include "network/room_member.h"

namespace {

using namespace std::chrono_literals;

bool WaitUntil(const std::function<bool()>& condition) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return condition();
}

bool WaitForJoined(const Network::RoomMember& member) {
    return WaitUntil([&member] {
        const auto state = member.GetState();
        return state == Network::RoomMember::State::Joined ||
               state == Network::RoomMember::State::Moderator;
    });
}

bool WaitForMembers(const Network::RoomMember& member, std::size_t count) {
    return WaitUntil(
        [&member, count] { return member.GetMemberInformation().size() >= count; });
}

u16 CreateRoomOnFreePort(Network::Room& room, u16 first_port) {
    for (u16 port = first_port; port < first_port + 100; ++port) {
        if (room.Create("Avatar room", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {})) {
            return port;
        }
    }
    return 0;
}

void CheckAvatar(const Network::RoomMember::MemberList& members, const std::string& nickname,
                 const std::string& expected) {
    for (const auto& member : members) {
        if (member.nickname == nickname) {
            CHECK(member.avatar_data == expected);
            return;
        }
    }
    FAIL("Member not found: " << nickname);
}

}

TEST_CASE("Room broadcasts every member's profile avatar", "[network][room]") {
    REQUIRE(Network::Init());
    struct Shutdown {
        ~Shutdown() {
            Network::Shutdown();
        }
    } shutdown;

    Network::Room room;
    Network::RoomMember host;
    Network::RoomMember guest;
    const u16 port = CreateRoomOnFreePort(room, 42100);
    REQUIRE(port != 0);

    const std::string host_avatar = "host-profile-avatar";
    const std::string guest_avatar = "guest-profile-avatar";

    host.Join("host", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "", host_avatar);
    REQUIRE(WaitForJoined(host));
    guest.Join("guest", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "", guest_avatar);
    REQUIRE(WaitForJoined(guest));
    REQUIRE(WaitForMembers(host, 2));
    REQUIRE(WaitForMembers(guest, 2));

    CheckAvatar(host.GetMemberInformation(), "host", host_avatar);
    CheckAvatar(host.GetMemberInformation(), "guest", guest_avatar);
    CheckAvatar(guest.GetMemberInformation(), "host", host_avatar);
    CheckAvatar(guest.GetMemberInformation(), "guest", guest_avatar);

    guest.Leave();
    host.Leave();
    room.Destroy();
}

TEST_CASE("Room drops oversized profile avatars without rejecting the join", "[network][room]") {
    REQUIRE(Network::Init());
    struct Shutdown {
        ~Shutdown() {
            Network::Shutdown();
        }
    } shutdown;

    Network::Room room;
    Network::RoomMember member;
    const u16 port = CreateRoomOnFreePort(room, 42300);
    REQUIRE(port != 0);

    const std::string oversized(Network::MaxAvatarSize + 1, 'x');
    member.Join("host", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "", oversized);
    REQUIRE(WaitForJoined(member));
    REQUIRE(member.GetMemberInformation().size() == 1);
    CHECK(member.GetMemberInformation()[0].avatar_data.empty());

    member.Leave();
    room.Destroy();
}
