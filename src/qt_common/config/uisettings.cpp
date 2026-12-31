// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <QColor>
#include <QPalette>
#include <QSettings>
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "qt_common/config/uisettings.h"

#ifndef CANNOT_EXPLICITLY_INSTANTIATE
namespace Settings {
template class Setting<bool>;
template class Setting<std::string>;
template class Setting<u16, true>;
template class Setting<u32>;
template class Setting<u8, true>;
template class Setting<u8>;
template class Setting<unsigned long long>;
}
#endif

namespace FS = Common::FS;

namespace UISettings {

const Theme& GetTheme(std::string_view id) {
    if (id == "default" || id == "colorful") {
        id = "default_dark";
    } else if (id == "qdarkstyle" || id == "colorful_dark" || id == "qdarkstyle_midnight_blue" ||
               id == "colorful_midnight_blue") {
        id = "default_dark";
    }

    for (const auto& theme : themes) {
        if (id == theme.id) {
            return theme;
        }
    }
    return themes.front();
}

const Theme* ThemeForPalette(const QPalette& palette) {
    const auto matches = [&palette](u32 expected, QPalette::ColorRole role,
                                    QPalette::ColorGroup group = QPalette::Active) {
        return (palette.color(group, role).rgb() & 0xFFFFFFu) == expected;
    };
    for (const auto& theme : themes) {
        const auto& colors = theme.palette;
        if (matches(colors.window, QPalette::Window) &&
            matches(colors.base, QPalette::Base) &&
            matches(colors.alternate_base, QPalette::AlternateBase) &&
            matches(colors.button, QPalette::Button) &&
            matches(colors.text, QPalette::WindowText) &&
            matches(colors.text, QPalette::Text) &&
            matches(colors.text, QPalette::ButtonText) &&
            matches(colors.disabled_text, QPalette::Text, QPalette::Disabled) &&
            matches(colors.light, QPalette::Light) &&
            matches(colors.midlight, QPalette::Midlight) &&
            matches(colors.mid, QPalette::Mid) &&
            matches(colors.dark, QPalette::Dark) &&
            matches(colors.shadow, QPalette::Shadow) &&
            matches(colors.highlight, QPalette::Highlight) &&
            matches(colors.highlighted_text, QPalette::HighlightedText) &&
            matches(colors.link, QPalette::Link) &&
            matches(colors.link_visited, QPalette::LinkVisited)) {
            return &theme;
        }
    }
    return nullptr;
}

QPalette MakePalette(const Theme& theme) {
    const auto& colors = theme.palette;
    const auto color = [](u32 value) { return QColor::fromRgb(static_cast<QRgb>(value)); };
    QPalette palette;

    palette.setColor(QPalette::Window, color(colors.window));
    palette.setColor(QPalette::Base, color(colors.base));
    palette.setColor(QPalette::AlternateBase, color(colors.alternate_base));
    palette.setColor(QPalette::Button, color(colors.button));
    palette.setColor(QPalette::WindowText, color(colors.text));
    palette.setColor(QPalette::Text, color(colors.text));
    palette.setColor(QPalette::ButtonText, color(colors.text));
    palette.setColor(QPalette::BrightText, Qt::white);
    palette.setColor(QPalette::PlaceholderText, color(colors.disabled_text));
    palette.setColor(QPalette::ToolTipBase, color(colors.base));
    palette.setColor(QPalette::ToolTipText, color(colors.text));
    palette.setColor(QPalette::Light, color(colors.light));
    palette.setColor(QPalette::Midlight, color(colors.midlight));
    palette.setColor(QPalette::Mid, color(colors.mid));
    palette.setColor(QPalette::Dark, color(colors.dark));
    palette.setColor(QPalette::Shadow, color(colors.shadow));
    palette.setColor(QPalette::Highlight, color(colors.highlight));
    palette.setColor(QPalette::HighlightedText, color(colors.highlighted_text));
    palette.setColor(QPalette::Link, color(colors.link));
    palette.setColor(QPalette::LinkVisited, color(colors.link_visited));
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    palette.setColor(QPalette::Accent, color(colors.highlight));
#endif

    palette.setColor(QPalette::Disabled, QPalette::WindowText, color(colors.disabled_text));
    palette.setColor(QPalette::Disabled, QPalette::Text, color(colors.disabled_text));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, color(colors.disabled_text));
    palette.setColor(QPalette::Disabled, QPalette::Button, color(colors.window));
    palette.setColor(QPalette::Disabled, QPalette::Highlight, color(colors.mid));
    palette.setColor(QPalette::Disabled, QPalette::HighlightedText, color(colors.base));

    return palette;
}

Values values = {};

u32 CalculateWidth(u32 height, Settings::AspectRatio ratio) {
    switch (ratio) {
    case Settings::AspectRatio::R4_3:
        return height * 4 / 3;
    case Settings::AspectRatio::R21_9:
        return height * 21 / 9;
    case Settings::AspectRatio::R16_10:
        return height * 16 / 10;
    case Settings::AspectRatio::R16_9:
    case Settings::AspectRatio::Stretch:
        break;
    }
    return height * 16 / 9;
}

Settings::Setting<u32, true>& IconPercentSetting(Settings::GameListMode mode) {
    switch (mode) {
    case Settings::GameListMode::GridView:
        return values.grid_icon_percent;
    case Settings::GameListMode::CarouselView:
        return values.carousel_icon_percent;
    default:
        return values.tree_icon_percent;
    }
}

Settings::Setting<u32, true>& FixedIconSizeSetting(Settings::GameListMode mode) {
    switch (mode) {
    case Settings::GameListMode::GridView:
        return values.grid_icon_size;
    case Settings::GameListMode::CarouselView:
        return values.carousel_icon_size;
    default:
        return values.game_icon_size;
    }
}

Settings::Setting<u32, true>& IconSizeSetting(Settings::GameListMode mode) {
    return values.fixed_game_icon_size.GetValue() ? FixedIconSizeSetting(mode)
                                                 : IconPercentSetting(mode);
}

IconSizeRange IconRange(Settings::GameListMode mode) {
    if (!values.fixed_game_icon_size.GetValue()) {
        return RelativeIconRange(mode);
    }
    switch (mode) {
    case Settings::GameListMode::GridView:
        return GridIconPixels;
    case Settings::GameListMode::CarouselView:
        return CarouselIconPixels;
    default:
        return TreeIconPixels;
    }
}

void SaveWindowState() {
    const auto window_state_config_loc =
        FS::PathToUTF8String(FS::GetEdenPath(FS::EdenPath::ConfigDir) / "window_state.ini");

    void(FS::CreateParentDir(window_state_config_loc));
    QSettings config(QString::fromStdString(window_state_config_loc), QSettings::IniFormat);

    config.setValue(QStringLiteral("geometry"), values.geometry);
    config.setValue(QStringLiteral("state"), values.state);
    config.setValue(QStringLiteral("geometryRenderWindow"), values.renderwindow_geometry);
    config.setValue(QStringLiteral("gamePropertiesSize"), values.game_properties_size);

    config.sync();
}

void RestoreWindowState(std::unique_ptr<QtConfig>& qtConfig) {
    const auto window_state_config_loc =
        FS::PathToUTF8String(FS::GetEdenPath(FS::EdenPath::ConfigDir) / "window_state.ini");

    if (!FS::Exists(window_state_config_loc) && qtConfig->Exists("UI", "UILayout\\geometry")) {
        const auto config_loc =
            FS::PathToUTF8String(FS::GetEdenPath(FS::EdenPath::ConfigDir) / "qt-config.ini");
        QSettings config(QString::fromStdString(config_loc), QSettings::IniFormat);

        config.beginGroup(QStringLiteral("UI"));
        config.beginGroup(QStringLiteral("UILayout"));
        values.geometry = config.value(QStringLiteral("geometry")).toByteArray();
        values.state = config.value(QStringLiteral("state")).toByteArray();
        values.renderwindow_geometry =
            config.value(QStringLiteral("geometryRenderWindow")).toByteArray();
        config.endGroup();
        config.endGroup();
        return;
    }

    void(FS::CreateParentDir(window_state_config_loc));
    const QSettings config(QString::fromStdString(window_state_config_loc), QSettings::IniFormat);

    values.geometry = config.value(QStringLiteral("geometry")).toByteArray();
    values.state = config.value(QStringLiteral("state")).toByteArray();
    values.renderwindow_geometry =
        config.value(QStringLiteral("geometryRenderWindow")).toByteArray();
    values.game_properties_size = config.value(QStringLiteral("gamePropertiesSize")).toSize();
}

}
