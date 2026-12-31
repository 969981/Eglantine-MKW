// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include <QWidget>

class QLabel;
class QListWidget;
class QPushButton;

namespace Core {
class System;
}

namespace Core::Cloud {
class Manager;
}



class ConfigureCloud : public QWidget {
    Q_OBJECT

public:
    explicit ConfigureCloud(Core::System& system_, QWidget* parent = nullptr);
    ~ConfigureCloud() override;

signals:
    void CloudConfigurationChanged();

private:
    void changeEvent(QEvent* event) override;

    void RetranslateUI();
    void Refresh();
    void OpenSetupWizard();
    void AddBackup();
    void RemoveSelected();
    void ShowContextMenu(const QPoint& pos);
    void EditSelected();
    void ManageSelected();
    void UpdateControls();

    Core::System& system;
    std::unique_ptr<Core::Cloud::Manager> manager;
    QListWidget* list;
    QPushButton* setup_button;
    QPushButton* add_button;
    QPushButton* remove_button;
    QLabel* hint;
};
