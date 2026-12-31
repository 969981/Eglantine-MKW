// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <QDialog>
#include <QWidget>

#include "common/uuid.h"

class QCheckBox;
class QHBoxLayout;
class QPushButton;
class QScrollArea;

namespace Core {
class System;
}

namespace Core::Cloud {
class Manager;
}





class ProfilePickerDialog : public QDialog {
    Q_OBJECT

public:
    explicit ProfilePickerDialog(Core::System& system, QWidget* parent = nullptr);
    ~ProfilePickerDialog() override;

    [[nodiscard]] std::optional<Common::UUID> SelectedProfile() const;

private:
    void changeEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

    void RetranslateUI();
    void Rebuild();
    void Select(int index);
    void Activate(int index);
    void AddProfile();
    void ManageSaves();
    void UpdateControls();

    Core::System& system;
    std::unique_ptr<Core::Cloud::Manager> cloud;
    QScrollArea* scroll;
    QWidget* tiles_widget;
    QHBoxLayout* tiles_layout;
    QCheckBox* show_picker_check;
    QPushButton* manage_button;
    QPushButton* close_button;
    std::vector<Common::UUID> profiles;
    std::vector<QWidget*> tiles;
    std::vector<std::function<void(bool)>> tile_selectors;
    int selected = -1;
};
