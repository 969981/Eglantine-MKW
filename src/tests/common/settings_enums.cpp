// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <catch2/catch_test_macros.hpp>

#include "common/settings_enums.h"

TEST_CASE("Setting enum names round-trip through the generated table", "[common][settings]") {
    using Settings::AudioEngine;
    const auto names = Settings::EnumMetadata<AudioEngine>::Canonicalizations();
    REQUIRE_FALSE(names.empty());
    CHECK(names.front().second == Settings::EnumMetadata<AudioEngine>::GetFirst());
    CHECK(names.back().second == Settings::EnumMetadata<AudioEngine>::GetLast());
    CHECK(Settings::CanonicalizeEnum(AudioEngine::Cubeb) == "cubeb");
    for (const auto& [name, value] : names) {
        CHECK(Settings::CanonicalizeEnum(value) == name);
        CHECK(Settings::ToEnum<AudioEngine>(std::string{name}) == value);
    }
}

TEST_CASE("Unknown setting enum names and values retain their fallbacks", "[common][settings]") {
    using Settings::RendererBackend;
    CHECK(Settings::CanonicalizeEnum(RendererBackend{}) == "unknown");
    CHECK(Settings::ToEnum<RendererBackend>("invalid") == RendererBackend{});
    CHECK(Settings::ToEnum<RendererBackend>("Vulkan") == RendererBackend::Vulkan);
}
