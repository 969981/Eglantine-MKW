// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <set>
#include <string_view>
#include <vector>
#include <QByteArray>
#include <QMetaType>
#include <QPalette>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>
#include <qdir.h>
#include "common/common_types.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "qt_common/config/qt_config.h"

using Settings::Category;
using Settings::ConfirmStop;
using Settings::Setting;
using Settings::SwitchableSetting;

#ifndef CANNOT_EXPLICITLY_INSTANTIATE
namespace Settings {
extern template class Setting<bool>;
extern template class Setting<std::string>;
extern template class Setting<u16, true>;
extern template class Setting<u32>;
extern template class Setting<u8, true>;
extern template class Setting<u8>;
extern template class Setting<unsigned long long>;
}
#endif

namespace UISettings {

struct ContextualShortcut {
    std::string keyseq;
    std::string controller_keyseq;
    int context;
    bool repeat;
};

struct Shortcut {
    std::string name;
    std::string group;
    ContextualShortcut shortcut;
};

struct ThemePalette {
    u32 window;
    u32 base;
    u32 alternate_base;
    u32 button;
    u32 text;
    u32 disabled_text;
    u32 light;
    u32 midlight;
    u32 mid;
    u32 dark;
    u32 shadow;
    u32 highlight;
    u32 highlighted_text;
    u32 link;
    u32 link_visited;
};

inline constexpr u32 NoThemeColor = 0xFFFFFFFF;

inline constexpr bool HasThemeColor(u32 color) {
    return color != NoThemeColor;
}

struct Theme {
    const char* name;
    const char* id;
    ThemePalette palette;
    bool dark;
    bool high_contrast;
    u32 gpu_fast_color;
    u32 gpu_accurate_color;
    u32 gpu_accurate_text_color;
    u32 focus_color;
    u32 muted_color;
    u32 success_color;
    u32 accent_hover_color;
    u32 accent_pressed_color;
    u32 library_selected_color;
};

inline constexpr char system_theme[] = "system";
inline constexpr char default_theme[] = "system";
#include "qt_common/config/ui_tables.inc"
const Theme& GetTheme(std::string_view id);
const Theme* ThemeForPalette(const QPalette& palette);
QPalette MakePalette(const Theme& theme);

struct GameDir {
    std::string path;
    bool deep_scan = false;
    bool expanded = false;
    bool operator==(const GameDir& rhs) const {
        return path == rhs.path;
    }
    bool operator!=(const GameDir& rhs) const {
        return !operator==(rhs);
    }
};

struct GameEntry {
    QString path;
    u64 program_id{};

    bool operator==(const GameEntry&) const = default;
};

struct IconSizeRange {
    u32 minimum;
    u32 normal;
    u32 maximum;
};

inline constexpr IconSizeRange TreeIconPercent{5, 10, 20};
inline constexpr IconSizeRange GridIconPercent{10, 14, 35};
inline constexpr IconSizeRange CarouselIconPercent{30, 60, 90};

constexpr u32 MaxGameIconSize = 256;
inline constexpr IconSizeRange TreeIconPixels{64, 64, MaxGameIconSize};
inline constexpr IconSizeRange GridIconPixels{64, 128, MaxGameIconSize};
inline constexpr IconSizeRange CarouselIconPixels{64, 256, 512};

constexpr IconSizeRange RelativeIconRange(Settings::GameListMode mode) {
    switch (mode) {
    case Settings::GameListMode::GridView:
        return GridIconPercent;
    case Settings::GameListMode::CarouselView:
        return CarouselIconPercent;
    default:
        return TreeIconPercent;
    }
}

struct Values {
#include "qt_common/config/uisettings_values.inc"
};

extern Values values;

u32 CalculateWidth(u32 height, Settings::AspectRatio ratio);

IconSizeRange IconRange(Settings::GameListMode mode);
Settings::Setting<u32, true>& IconSizeSetting(Settings::GameListMode mode);
Settings::Setting<u32, true>& FixedIconSizeSetting(Settings::GameListMode mode);
Settings::Setting<u32, true>& IconPercentSetting(Settings::GameListMode mode);

void SaveWindowState();
void RestoreWindowState(std::unique_ptr<QtConfig>& qtConfig);

}

Q_DECLARE_METATYPE(UISettings::GameDir*);

Q_DECLARE_METATYPE(Settings::GpuAccuracy);
Q_DECLARE_METATYPE(Settings::DmaAccuracy);
Q_DECLARE_METATYPE(Settings::FullscreenMode);
Q_DECLARE_METATYPE(Settings::NvdecEmulation);
Q_DECLARE_METATYPE(Settings::ResolutionSetup);
Q_DECLARE_METATYPE(Settings::ScalingFilter);
Q_DECLARE_METATYPE(Settings::AntiAliasing);
Q_DECLARE_METATYPE(Settings::RendererBackend);
Q_DECLARE_METATYPE(Settings::AstcRecompression);
Q_DECLARE_METATYPE(Settings::AstcDecodeMode);
Q_DECLARE_METATYPE(Settings::SpirvOptimizeMode);
