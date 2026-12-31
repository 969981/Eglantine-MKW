// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/util/profile_picker_dialog.h"

#include <algorithm>
#include <functional>
#include <utility>

#include <QCheckBox>
#include <QDesktopServices>
#include <QEnterEvent>
#include <QEvent>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QUrl>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/string_util.h"
#include "configuration/system/new_user_dialog.h"
#include "core/cloud/manager.h"
#include "core/core.h"
#include "core/file_sys/savedata_factory.h"
#include "core/hle/service/acc.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/configuration/profile_images.h"
#include "yuzu/configuration/profile_utils.h"

namespace {
constexpr int CardWidth = 112;
constexpr int CardHeight = 140;
constexpr int NameHeight = 28;
constexpr int CardRadius = 8;



class ProfileTile final : public QFrame {
public:
    ProfileTile(QPixmap picture, QString name, QWidget* parent)
        : QFrame(parent), image{std::move(picture)}, text{std::move(name)} {
        setObjectName(QStringLiteral("profileTile"));
        setFixedSize(CardWidth, CardHeight);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
    }

    void SetSelected(bool value) {
        if (selected != value) {
            selected = value;
            update();
        }
    }

    std::function<void()> on_click;
    std::function<void()> on_double_click;

protected:
    void paintEvent(QPaintEvent* event) override {
        QPainter painter{this};
        painter.setRenderHint(QPainter::Antialiasing);

        const QRectF card{0.5, 0.5, width() - 1.0, height() - 1.0};
        QPainterPath shape;
        shape.addRoundedRect(card, CardRadius, CardRadius);

        QColor background = palette().color(QPalette::Button);
        if (selected) {
            background = palette().color(QPalette::Highlight);
        } else if (hovered) {
            background = background.lighter(118);
        }
        painter.fillPath(shape, background);

        if (!image.isNull()) {
            painter.save();
            painter.setClipPath(shape);
            const QRectF area{0.0, 0.0, static_cast<qreal>(width()),
                              static_cast<qreal>(height() - NameHeight)};
            const QSizeF source_size = image.size();
            const qreal scale =
                std::max(area.width() / source_size.width(), area.height() / source_size.height());
            const QSizeF shown = source_size * scale;
            const QRectF source{(shown.width() - area.width()) / scale / 2.0,
                                (shown.height() - area.height()) / scale / 2.0,
                                area.width() / scale, area.height() / scale};
            painter.drawPixmap(area, image, source);
            painter.restore();
        }

        painter.setPen(selected ? palette().color(QPalette::HighlightedText)
                                : palette().color(QPalette::ButtonText));
        const QFontMetrics metrics{font()};
        const QString shown = metrics.elidedText(text, Qt::ElideRight, width() - 12);
        painter.drawText(QRectF{0.0, static_cast<qreal>(height() - NameHeight),
                                static_cast<qreal>(width()), static_cast<qreal>(NameHeight)},
                         Qt::AlignCenter, shown);

        event->accept();
    }

    void enterEvent(QEnterEvent* event) override {
        hovered = true;
        update();
        QFrame::enterEvent(event);
    }

    void leaveEvent(QEvent* event) override {
        hovered = false;
        update();
        QFrame::leaveEvent(event);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (on_click != nullptr) {
            on_click();
        }
        QFrame::mousePressEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (on_double_click != nullptr) {
            on_double_click();
        }
        QFrame::mouseDoubleClickEvent(event);
    }

private:
    QPixmap image;
    QString text;
    bool selected{};
    bool hovered{};
};


QPixmap PlusIcon(const QWidget& widget) {
    QPixmap icon{CardWidth, CardHeight - NameHeight};
    icon.fill(Qt::transparent);

    QPainter painter{&icon};
    painter.setRenderHint(QPainter::Antialiasing);

    QColor plus = widget.palette().color(QPalette::ButtonText);
    plus.setAlpha(150);
    QPen pen{plus, 2.5};
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    const qreal middle_x = (CardWidth) / 2.0;
    const qreal middle_y = (CardHeight - NameHeight) / 2.0;
    painter.drawLine(QPointF{middle_x - 14, middle_y}, QPointF{middle_x + 14, middle_y});
    painter.drawLine(QPointF{middle_x, middle_y - 14}, QPointF{middle_x, middle_y + 14});
    return icon;
}

QString AccountName(Service::Account::ProfileManager& manager, const Common::UUID& uuid) {
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile)) {
        return {};
    }
    return QString::fromStdString(Common::StringFromFixedZeroTerminatedBuffer(
        reinterpret_cast<const char*>(profile.username.data()), profile.username.size()));
}
}

ProfilePickerDialog::ProfilePickerDialog(Core::System& system_, QWidget* parent)
    : QDialog(parent), system{system_} {
    setWindowTitle(tr("User Profiles"));
    setMinimumWidth(720);

    cloud = std::make_unique<Core::Cloud::Manager>(
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "profiles.json");
    cloud->Load();

    tiles_widget = new QWidget;
    tiles_layout = new QHBoxLayout(tiles_widget);
    tiles_layout->setContentsMargins(4, 4, 4, 4);
    tiles_layout->setSpacing(8);

    tiles_layout->addStretch(1);

    scroll = new QScrollArea(this);
    scroll->setWidget(tiles_widget);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::StyledPanel);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setFixedHeight(CardHeight + 26);

    show_picker_check = new QCheckBox(this);
    manage_button = new QPushButton(this);
    close_button = new QPushButton(this);

    auto* buttons = new QHBoxLayout;
    buttons->addWidget(manage_button);
    buttons->addStretch();
    buttons->addWidget(close_button);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(scroll, 1);
    layout->addWidget(show_picker_check);
    layout->addLayout(buttons);

    connect(show_picker_check, &QCheckBox::toggled, this, [](bool checked) {
        UISettings::values.show_profile_picker = checked;
    });
    connect(manage_button, &QPushButton::clicked, this, &ProfilePickerDialog::ManageSaves);
    connect(close_button, &QPushButton::clicked, this, &QDialog::reject);

    RetranslateUI();
    show_picker_check->setChecked(UISettings::values.show_profile_picker.GetValue());
    Rebuild();
}

ProfilePickerDialog::~ProfilePickerDialog() = default;

void ProfilePickerDialog::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }
    QDialog::changeEvent(event);
}

void ProfilePickerDialog::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        Activate(selected);
        return;
    }
    QDialog::keyPressEvent(event);
}

void ProfilePickerDialog::RetranslateUI() {
    show_picker_check->setText(tr("Show profile picker when starting a game"));
    manage_button->setText(tr("Manage Saves"));
    close_button->setText(tr("Close"));
}

void ProfilePickerDialog::Rebuild() {
    const std::optional<Common::UUID> previous = SelectedProfile();

    while (QLayoutItem* item = tiles_layout->takeAt(0)) {
        if (QWidget* widget = item->widget(); widget != nullptr) {
            widget->deleteLater();
        }
        delete item;
    }

    profiles.clear();
    tiles.clear();
    tile_selectors.clear();
    selected = -1;

    auto& manager = system.GetProfileManager();
    for (std::size_t index = 0; index < manager.GetUserCount(); ++index) {
        const auto uuid = manager.GetUser(index);
        if (!uuid) {
            continue;
        }

        const int position = static_cast<int>(profiles.size());
        profiles.push_back(*uuid);

        QString name = AccountName(manager, *uuid);
        if (cloud != nullptr) {
            const QString raw = QString::fromStdString(uuid->RawString());
            const bool linked = std::ranges::any_of(
                cloud->Config().profiles, [&raw](const Core::Cloud::CloudProfileLink& link) {
                    return QString::fromStdString(link.account_uuid)
                               .compare(raw, Qt::CaseInsensitive) == 0;
                });
            if (linked) {
                name += QString::fromUtf8(" ⇄");
            }
        }

        auto* tile = new ProfileTile(NewUserDialog::GetIcon(*uuid), name, tiles_widget);
        tile->on_click = [this, position] { Select(position); };
        tile->on_double_click = [this, position] { Activate(position); };
        tiles_layout->addWidget(tile);
        tiles.push_back(tile);
        tile_selectors.push_back([tile](bool on) { tile->SetSelected(on); });
    }

    auto* add = new ProfileTile(PlusIcon(*this), tr("Add"), tiles_widget);
    add->on_click = [this, position = static_cast<int>(profiles.size())] { Select(position); };
    add->on_double_click = [this] { AddProfile(); };
    tiles_layout->addWidget(add);
    tiles.push_back(add);
    tile_selectors.push_back([add](bool on) { add->SetSelected(on); });

    tiles_layout->addStretch(1);

    if (previous) {
        const auto it = std::ranges::find(profiles, *previous);
        if (it != profiles.end()) {
            Select(static_cast<int>(std::distance(profiles.begin(), it)));
            return;
        }
    }
    if (!profiles.empty()) {
        Select(0);
    }


    const int needed = 32 + static_cast<int>(tiles.size()) * (CardWidth + 8);
    const int width = std::clamp(needed, 520, 960);
    setMinimumWidth(width);
    layout()->activate();
    resize(width, sizeHint().height());

    UpdateControls();
}

void ProfilePickerDialog::Select(int index) {
    selected = index;

    for (std::size_t row = 0; row < tile_selectors.size(); ++row) {
        tile_selectors[row](static_cast<int>(row) == index);
    }
    UpdateControls();
}

void ProfilePickerDialog::Activate(int index) {
    if (index < 0 || index >= static_cast<int>(profiles.size())) {
        AddProfile();
        return;
    }
    Select(index);
    accept();
}

std::optional<Common::UUID> ProfilePickerDialog::SelectedProfile() const {
    if (selected < 0 || selected >= static_cast<int>(profiles.size())) {
        return std::nullopt;
    }
    return profiles[static_cast<size_t>(selected)];
}

void ProfilePickerDialog::AddProfile() {
    NewUserDialog dialog{*cloud, this};

    connect(&dialog, &NewUserDialog::userAdded, this, [this](User user) {
        auto& manager = system.GetProfileManager();

        if (!manager.UserExists(user.uuid)) {
            if (manager.CreateNewUser(user.uuid, user.username.toStdString()).IsError()) {
                QMessageBox::warning(this, tr("New profile"),
                                     tr("The profile could not be created."));
                return;
            }
            manager.WriteUserSaveFile();
            manager.ResetUserSaveFile();
        }

        QString error;
        if (!ProfileImages::Save(user.uuid, user.pixmap, &error)) {
            QMessageBox::warning(this, tr("Profile image"), error);
        }

        ApplyProfilePickerDefault(system);
        show_picker_check->setChecked(UISettings::values.show_profile_picker.GetValue());
        Rebuild();
    });

    dialog.exec();
}

void ProfilePickerDialog::ManageSaves() {
    const auto uuid = SelectedProfile();
    const auto save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);

    QString path = QString::fromStdString(Common::FS::PathToUTF8String(save_dir));
    if (uuid) {
        const std::string user_root =
            FileSys::SaveDataFactory::GetUserGameSaveDataRoot(uuid->AsU128(), false);
        path += QString::fromStdString(user_root);
    }

    if (!QFileInfo::exists(path)) {
        path = QString::fromStdString(Common::FS::PathToUTF8String(save_dir));
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void ProfilePickerDialog::UpdateControls() {
    manage_button->setEnabled(SelectedProfile().has_value());
}
