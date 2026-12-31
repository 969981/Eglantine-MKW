// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <bitset>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "common/cpu_features.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"

namespace {
constexpr std::array<u64, 5> calls_order{{2, 0, 1, 4, 3}};
std::array<s64, 5> delays{};
std::bitset<5> callbacks_ran_flags;
u64 expected_callback = 0;

template <unsigned int IDX>
std::optional<std::chrono::nanoseconds> HostCallbackTemplate(s64 time,
                                                             std::chrono::nanoseconds ns_late) {
    static_assert(IDX < callbacks_ran_flags.size(), "IDX out of range");
    callbacks_ran_flags.set(IDX);
    delays[IDX] = ns_late.count();
    ++expected_callback;
    return std::nullopt;
}

struct ScopeInit final {
    ScopeInit() {
        callbacks_ran_flags.reset();
        delays.fill(0);
        expected_callback = 0;
        core_timing.Initialize([]() {});
    }

    Core::Timing::CoreTiming core_timing;
};

u64 TestTimerSpeed(Core::Timing::CoreTiming& core_timing) {
    const u64 start = core_timing.GetGlobalTimeNs().count();
    volatile u64 placebo = 0;
    for (std::size_t i = 0; i < 1000; i++) {
        placebo = placebo + core_timing.GetGlobalTimeNs().count();
    }
    const u64 end = core_timing.GetGlobalTimeNs().count();
    return end - start;
}

}

TEST_CASE("CoreTiming[BasicOrder]", "[core]") {
    ScopeInit guard;
    auto& core_timing = guard.core_timing;
    std::vector<std::shared_ptr<Core::Timing::EventType>> events{
        Core::Timing::CreateEvent("callbackA", HostCallbackTemplate<0>),
        Core::Timing::CreateEvent("callbackB", HostCallbackTemplate<1>),
        Core::Timing::CreateEvent("callbackC", HostCallbackTemplate<2>),
        Core::Timing::CreateEvent("callbackD", HostCallbackTemplate<3>),
        Core::Timing::CreateEvent("callbackE", HostCallbackTemplate<4>),
    };

    expected_callback = 0;

    core_timing.SyncPause(true);

    const u64 one_micro = 1000U;
    for (std::size_t i = 0; i < events.size(); i++) {
        const u64 order = calls_order[i];
        const auto future_ns = std::chrono::nanoseconds{static_cast<s64>(i * one_micro + 100)};

        core_timing.ScheduleEvent(future_ns, events[order]);
    }
    REQUIRE(callbacks_ran_flags.none());

    core_timing.Pause(false);

    while (core_timing.HasPendingEvents())
        ;

    REQUIRE(callbacks_ran_flags.all());

    for (std::size_t i = 0; i < delays.size(); i++) {
        const double delay = static_cast<double>(delays[i]);
        const double micro = delay / 1000.0f;
        const double mili = micro / 1000.0f;
        printf("HostTimer Pausing Delay[%zu]: %.3f %.6f\n", i, micro, mili);
    }
}

TEST_CASE("CoreTiming[BasicOrderNoPausing]", "[core]") {
    ScopeInit guard;
    auto& core_timing = guard.core_timing;
    std::vector<std::shared_ptr<Core::Timing::EventType>> events{
        Core::Timing::CreateEvent("callbackA", HostCallbackTemplate<0>),
        Core::Timing::CreateEvent("callbackB", HostCallbackTemplate<1>),
        Core::Timing::CreateEvent("callbackC", HostCallbackTemplate<2>),
        Core::Timing::CreateEvent("callbackD", HostCallbackTemplate<3>),
        Core::Timing::CreateEvent("callbackE", HostCallbackTemplate<4>),
    };

    core_timing.SyncPause(true);
    core_timing.SyncPause(false);

    expected_callback = 0;

    const u64 start = core_timing.GetGlobalTimeNs().count();
    const u64 one_micro = 1000U;

    for (std::size_t i = 0; i < events.size(); i++) {
        const u64 order = calls_order[i];
        const auto future_ns = std::chrono::nanoseconds{static_cast<s64>(i * one_micro + 100)};
        core_timing.ScheduleEvent(future_ns, events[order]);
    }

    const u64 end = core_timing.GetGlobalTimeNs().count();
    const double scheduling_time = static_cast<double>(end - start);
    const double timer_time = static_cast<double>(TestTimerSpeed(core_timing));

    while (core_timing.HasPendingEvents())
        ;

    REQUIRE(callbacks_ran_flags.all());

    for (std::size_t i = 0; i < delays.size(); i++) {
        const double delay = static_cast<double>(delays[i]);
        const double micro = delay / 1000.0f;
        const double mili = micro / 1000.0f;
        printf("HostTimer No Pausing Delay[%zu]: %.3f %.6f\n", i, micro, mili);
    }

    const double micro = scheduling_time / 1000.0f;
    const double mili = micro / 1000.0f;
    printf("HostTimer No Pausing Scheduling Time: %.3f %.6f\n", micro, mili);
    printf("HostTimer No Pausing Timer Time: %.3f %.6f\n", timer_time / 1000.f,
           timer_time / 1000000.f);
}

TEST_CASE("CoreTiming keeps the Switch 2 guest counter independent of CPU clock", "[core][guest_counter]") {
    struct RestoreSettings {
        Settings::CpuClock cpu_clock = Settings::values.cpu_clock.GetValue();
        bool sync_core_speed = Settings::values.sync_core_speed.GetValue();
        bool switch2 = Settings::CurrentProgramIsSwitch2();

        ~RestoreSettings() {
            Settings::values.cpu_clock.SetValue(cpu_clock);
            Settings::values.sync_core_speed.SetValue(sync_core_speed);
            Settings::SetCurrentProgramIsSwitch2(switch2);
        }
    } restore_settings;

    Settings::values.sync_core_speed.SetValue(false);
    Core::Timing::CoreTiming timing;

    for (const bool switch2 : {true, false}) {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        for (const auto& [clock, mhz] :
             {std::pair{Settings::CpuClock::Normal, u64{1020}},
              std::pair{Settings::CpuClock::Boost, u64{1734}},
              std::pair{Settings::CpuClock::Overclock, u64{2040}}}) {
            const u64 scale = switch2 ? 1020 : mhz;
            Settings::values.cpu_clock.SetValue(clock);
            const u64 before = Common::g_wall_clock.GetCNTPCT();
            const u64 ticks = timing.GetClockTicks();
            const u64 after = Common::g_wall_clock.GetCNTPCT();
            CHECK(ticks >= before * scale / 1020);
            CHECK(ticks <= after * scale / 1020);
        }
    }
}

TEST_CASE("AdvanceEvents reports the earliest one-shot event separately", "[core][core_timing]") {
    Core::Timing::CoreTiming timing;
    const auto looping = Core::Timing::CreateEvent(
        "looping", [](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            return std::chrono::nanoseconds{1'000'000};
        });
    const auto one_shot = Core::Timing::CreateEvent(
        "one_shot", [](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            return std::nullopt;
        });
    const s64 base = timing.GetGlobalTimeNs().count() + 1'000'000'000;
    timing.ScheduleLoopingEvent(std::chrono::nanoseconds{base},
                                std::chrono::nanoseconds{1'000'000}, looping, true);
    timing.ScheduleEvent(std::chrono::nanoseconds{base + 4'000'000}, one_shot, true);

    const auto events = timing.AdvanceEvents();
    REQUIRE(events.next.has_value());
    REQUIRE(events.one_shot.has_value());
    CHECK(*events.next == base);
    CHECK(*events.one_shot == base + 4'000'000);
}

TEST_CASE("CoreTiming rearm coalesces restored duplicates by instance", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    const auto timer = Core::Timing::CreateEvent("rearm", HostCallbackTemplate<0>);
    const auto peer = Core::Timing::CreateEvent("rearm", HostCallbackTemplate<1>);
    for (int i = 0; i < 16; ++i) {
        timing.ScheduleEvent(1s + i * 1ms, timer, true);
    }
    timing.ScheduleEvent(2s, peer, true);
    const auto saved = timing.CaptureState();
    timing.ClearPendingEvents();
    REQUIRE(timing.RestoreState(saved));

    timing.RescheduleOneShotAt(3s, timer);
    timing.RescheduleOneShotAt(1s, timer);
    timing.RescheduleOneShotAt(2s, timer);
    const auto state = timing.CaptureState();
    REQUIRE(state.events.size() == 2);
    CHECK(state.events[0].instance_index == 1);
    CHECK(state.events[0].fifo_order == 16);
    CHECK(state.events[1].instance_index == 0);
    CHECK(state.events[1].fifo_order == saved.event_fifo_id + 2);
    CHECK(state.events[1].time == 2'000'000'000);
    CHECK(state.events[1].reschedule_time == 0);

    timing.UnscheduleEvent(timer);
    const auto remaining = timing.CaptureState();
    REQUIRE(remaining.events.size() == 1);
    CHECK(remaining.events.front().instance_index == 1);
}

TEST_CASE("CoreTiming rearm signals only an earlier or idle wait", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    const auto timer = Core::Timing::CreateEvent("rearm wake", HostCallbackTemplate<0>);
    timing.RescheduleOneShotAt(2s, timer);
    REQUIRE(timing.event.IsSet());
    timing.event.Reset();
    timing.RescheduleOneShotAt(3s, timer);
    CHECK_FALSE(timing.event.IsSet());
    timing.RescheduleOneShotAt(1s, timer);
    CHECK(timing.event.IsSet());
    timing.event.Reset();
    timing.wait_set = true;
    timing.RescheduleOneShotAt(4s, timer);
    CHECK(timing.event.IsSet());
    const auto state = timing.CaptureState();
    REQUIRE(state.events.size() == 1);
    CHECK(state.events.front().time == 4'000'000'000LL);
}

TEST_CASE("CoreTiming callback can replace its own loop with a one-shot", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    std::shared_ptr<Core::Timing::EventType> timer;
    int calls = 0;
    timer = Core::Timing::CreateEvent("rearm callback", [&](s64, std::chrono::nanoseconds) {
        if (++calls <= 2) {
            timing.RescheduleOneShotAt(0ns, timer);
        }
        return std::optional<std::chrono::nanoseconds>{1h};
    });
    timing.ScheduleLoopingEvent(0ns, 1h, timer, true);
    CHECK_FALSE(timing.Advance().has_value());
    CHECK(calls == 3);
}

TEST_CASE("CoreTiming drops a due event when its owner expires", "[core][core_timing][expired-owner]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    int fired = 0;
    const auto callback = [&](s64, std::chrono::nanoseconds) {
        ++fired;
        return std::nullopt;
    };
    {
        const auto expired = Core::Timing::CreateEvent("expired timer", callback);
        timing.ScheduleEvent(0ns, expired, true);
        timing.ScheduleLoopingEvent(0ns, 1s, expired, true);
    }
    const auto live = Core::Timing::CreateEvent("live timer", callback);
    timing.ScheduleEvent(0ns, live, true);
    CHECK_FALSE(timing.Advance().has_value());
    CHECK(fired == 1);
}

TEST_CASE("CoreTiming rearm preserves order at the same deadline", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    std::string order;
    const auto first = Core::Timing::CreateEvent("first", [&](s64, std::chrono::nanoseconds) {
        order += 'a';
        return std::nullopt;
    });
    const auto second = Core::Timing::CreateEvent("second", [&](s64, std::chrono::nanoseconds) {
        order += 'b';
        return std::nullopt;
    });
    timing.ScheduleEvent(0ns, first, true);
    timing.ScheduleEvent(0ns, second, true);
    timing.RescheduleOneShotAt(0ns, first);
    CHECK_FALSE(timing.Advance().has_value());
    CHECK(order == "ba");
}

TEST_CASE("CoreTiming rearm invalidates a running loop on another thread", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    Common::Event started;
    Common::Event resume;
    bool resumed{};
    const auto timer = Core::Timing::CreateEvent("loop", [&](s64, std::chrono::nanoseconds) {
        started.Set();
        resumed = resume.WaitFor(5s);
        return std::optional<std::chrono::nanoseconds>{1h};
    });

    timing.ScheduleLoopingEvent(0ns, 1h, timer, true);
    std::optional<s64> next;
    std::jthread worker{[&] { next = timing.Advance(); }};
    const bool running = started.WaitFor(5s);
    const auto deadline = timing.GetGlobalTimeNs() + 10s;
    timing.RescheduleOneShotAt(deadline, timer);
    resume.Set();
    worker.join();

    REQUIRE(running);
    REQUIRE(resumed);
    REQUIRE(next == deadline.count());
    const auto snapshot = timing.CaptureState();
    REQUIRE(snapshot.events.size() == 1);
    CHECK(snapshot.events.front().reschedule_time == 0);
    timing.UnscheduleEvent(timer);
    CHECK(timing.CaptureState().events.empty());
}

TEST_CASE("CoreTiming interrupts a host wait when a timer moves earlier", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Common::Event fired;
    const auto timer = Core::Timing::CreateEvent("wake", [&](s64, std::chrono::nanoseconds) {
        fired.Set();
        return std::nullopt;
    });
    const auto unrelated = Core::Timing::CreateEvent("other timer", HostCallbackTemplate<0>);
    ScopeInit guard;
    auto& timing = guard.core_timing;
    const auto now = timing.GetGlobalTimeNs();
    timing.ScheduleEvent(now + 1h, unrelated, true);
    timing.RescheduleOneShotAt(now + 2h, timer);
    timing.Pause(false);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (timing.event.IsSet() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    REQUIRE_FALSE(timing.event.IsSet());
    timing.RescheduleOneShotAt(now + 3h, timer);
    CHECK_FALSE(timing.event.IsSet());
    timing.RescheduleOneShotAt(0ns, timer);
    REQUIRE(fired.WaitFor(5s));
    timing.UnscheduleEvent(timer);
    REQUIRE(timing.CaptureState().events.size() == 1);
    timing.UnscheduleEvent(unrelated);
}

TEST_CASE("CoreTiming stops dispatch between due callbacks", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    int calls{};
    const auto timer = Core::Timing::CreateEvent("stop", [&](s64, std::chrono::nanoseconds) {
        ++calls;
        timing.RequestStop();
        return std::nullopt;
    });
    timing.ScheduleEvent(0ns, timer, true);
    timing.ScheduleEvent(0ns, timer, true);
    CHECK_FALSE(timing.Advance().has_value());
    CHECK(calls == 1);
    CHECK(timing.CaptureState().events.size() == 1);
}

TEST_CASE("CoreTiming rearm keeps distinct aliased event instances", "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    using Core::Timing::EventType;
    struct Timers {
        EventType left{HostCallbackTemplate<0>, "left"};
        EventType right{HostCallbackTemplate<1>, "right"};
    };
    auto timers = std::make_shared<Timers>();
    std::shared_ptr<EventType> left{timers, &timers->left};
    std::shared_ptr<EventType> right{timers, &timers->right};
    const auto now = timing.GetGlobalTimeNs();
    timing.ScheduleEvent(now + 2s, left, true);
    timing.ScheduleEvent(now + 1s, right, true);
    timing.RescheduleOneShotAt(now + 3s, left);
    REQUIRE(timing.Advance() == (now + 1s).count());
    timing.UnscheduleEvent(left);
    CHECK(timing.Advance() == (now + 1s).count());
    timing.UnscheduleEvent(right);
    CHECK_FALSE(timing.Advance());
}
