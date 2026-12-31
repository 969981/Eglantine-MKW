// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/settings_theme.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <QFont>
#include <QFontInfo>
#include <QGuiApplication>
#include <QPalette>
#include <QUrl>

#include "qt_common/config/uisettings.h"

namespace {
double Luminance(const QColor& color) {
    const auto linear = [](double c) {
        return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) +
           0.0722 * linear(color.blueF());
}

double Contrast(const QColor& a, const QColor& b) {
    const auto first = Luminance(a);
    const auto second = Luminance(b);
    return (std::max(first, second) + 0.05) / (std::min(first, second) + 0.05);
}

QColor Mix(const QColor& a, const QColor& b, qreal t) {
    return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * t,
                            a.greenF() + (b.greenF() - a.greenF()) * t,
                            a.blueF() + (b.blueF() - a.blueF()) * t, a.alphaF());
}
}

SettingsTheme::SettingsTheme(QObject* parent) : QObject(parent) {
    Update(QGuiApplication::palette());
}

QColor SettingsTheme::Border(const QPalette& palette) {
    const UISettings::Theme* theme = UISettings::ThemeForPalette(palette);
    if (theme != nullptr && theme->high_contrast) {
        return palette.color(QPalette::WindowText);
    }
    return QColor{0, 0, 0, 0};
}

QColor SettingsTheme::withAlpha(QColor color, qreal alpha) const {
    color.setAlphaF(alpha);
    return color;
}

QString SettingsTheme::iconUrl(const QString& name, const QColor& color) const {
    const auto format = color.alpha() == 255 ? QColor::HexRgb : QColor::HexArgb;
    return QStringLiteral("image://themeicon/%1?color=%2&rev=%3")
        .arg(name, QString::fromLatin1(QUrl::toPercentEncoding(color.name(format))))
        .arg(revision_);
}

void SettingsTheme::Update(const QPalette& palette) {
    window_ = palette.color(QPalette::Window);
    base_ = palette.color(QPalette::Base);
    alternate_base_ = palette.color(QPalette::AlternateBase);
    text_ = palette.color(QPalette::Text);
    window_text_ = palette.color(QPalette::WindowText);
    disabled_text_ = palette.color(QPalette::Disabled, QPalette::Text);
    button_ = palette.color(QPalette::Button);
    button_text_ = palette.color(QPalette::ButtonText);
    highlight_ = palette.color(QPalette::Highlight);
    highlighted_text_ = palette.color(QPalette::HighlightedText);
    mid_ = palette.color(QPalette::Mid);
    midlight_ = palette.color(QPalette::Midlight);
    dark_ = palette.color(QPalette::Dark);
    shadow_ = palette.color(QPalette::Shadow);
    placeholder_text_ = palette.color(QPalette::PlaceholderText);
    link_ = palette.color(QPalette::Link);
    border_ = Border(palette);

    const QFont font = QGuiApplication::font();
    font_family_ = font.family();
    font_size_ = font.pixelSize() > 0 ? font.pixelSize() : QFontInfo(font).pixelSize();
    dark_mode_ = qGray(window_.rgb()) < qGray(window_text_.rgb());
    const UISettings::Theme* matched = UISettings::ThemeForPalette(palette);
    const auto override_color = [matched](u32 field) {
        return matched != nullptr && UISettings::HasThemeColor(field)
                   ? QColor::fromRgb(static_cast<QRgb>(field))
                   : QColor{};
    };
    const bool high_contrast = matched != nullptr && matched->high_contrast;
    if (high_contrast) {
        border_ = Border(palette);
        border_light_ = border_;
    } else if (dark_mode_) {
        border_ = Mix(mid_, window_, 0.55);
        border_light_ = Mix(mid_, window_, 0.35);
    } else {
        border_ = mid_;
        border_light_ = Mix(mid_, text_, 0.15);
    }
    if (dark_mode_) {
        muted_ = Mix(text_, window_, 0.38);
    } else {
        muted_ = disabled_text_;
    }
    const QColor muted_override = override_color(matched ? matched->muted_color : 0);
    if (muted_override.isValid()) {
        muted_ = muted_override;
    }
    focus_ = highlight_;
    const QColor focus_override = override_color(matched ? matched->focus_color : 0);
    if (focus_override.isValid()) {
        focus_ = focus_override;
    }
    const std::array surfaces{window_, base_, alternate_base_, button_};
    const auto status = [&](QColor candidate) {
        for (int i = 0; i <= 100; ++i) {
            const QColor value = Mix(candidate, text_, i / 100.0);
            if (std::all_of(surfaces.begin(), surfaces.end(), [&](const QColor& surface) {
                    return Contrast(value, surface) >= 4.5 &&
                           Contrast(value, Mix(surface, value, 0.22)) >= 4.5;
                })) {
                return value;
            }
        }
        return text_;
    };
    const QColor success_override = override_color(matched ? matched->success_color : 0);
    success_ = status(success_override.isValid()
                          ? success_override
                          : (dark_mode_ ? QColor{0x4a, 0xde, 0x80} : QColor{0x18, 0x75, 0x39}));
    warning_ = status(dark_mode_ ? QColor{0xe0, 0xa8, 0x00} : QColor{0x8a, 0x55, 0x00});
    error_ = status(dark_mode_ ? QColor{0xf8, 0x71, 0x71} : QColor{0xb3, 0x22, 0x22});
    on_success_ = Contrast(window_, success_) >= Contrast(text_, success_) ? window_ : text_;
    accent_hover_ = Mix(highlight_, highlighted_text_, 0.06);
    accent_pressed_ = Mix(highlight_, highlighted_text_, 0.12);
    if (Contrast(accent_hover_, highlighted_text_) < 4.5) {
        accent_hover_ = highlight_;
    }
    if (Contrast(accent_pressed_, highlighted_text_) < 4.5) {
        accent_pressed_ = highlight_;
    }
    const QColor accent_hover_override =
        override_color(matched ? matched->accent_hover_color : 0);
    if (accent_hover_override.isValid()) {
        accent_hover_ = accent_hover_override;
    }
    const QColor accent_pressed_override =
        override_color(matched ? matched->accent_pressed_color : 0);
    if (accent_pressed_override.isValid()) {
        accent_pressed_ = accent_pressed_override;
    }
    library_card_ = button_;
    const auto libraryState = [&](qreal amount) {
        for (int i = 100; i >= 0; --i) {
            const auto value = Mix(library_card_, highlight_, amount * i / 100.0);
            if (Contrast(value, text_) >= 4.5 && Contrast(value, highlight_) >= 3.0) {
                return value;
            }
        }
        return library_card_;
    };
    library_hover_ = libraryState(0.12);
    library_selected_ = libraryState(0.30);
    const QColor library_selected_override =
        override_color(matched ? matched->library_selected_color : 0);
    if (library_selected_override.isValid()) {
        library_selected_ = library_selected_override;
    }
    library_unfocused_ = libraryState(0.18);
    const std::array library_surfaces{library_card_, library_hover_, library_selected_,
                                      library_unfocused_};
    library_secondary_ = std::all_of(library_surfaces.begin(), library_surfaces.end(),
                                     [&](const QColor& surface) {
                                         return Contrast(muted_, surface) >= 4.5;
                                     })
                             ? muted_
                             : text_;
    ++revision_;

    emit changed();
}
