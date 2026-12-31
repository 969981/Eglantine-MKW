// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/configure_cloud.h"

#include <filesystem>

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QMenu>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/cloud/manager.h"
#include "yuzu/configuration/cloud_backup_dialog.h"
#include "yuzu/configuration/cloud_setup_wizard.h"

namespace fs = std::filesystem;

ConfigureCloud::ConfigureCloud(Core::System& system_, QWidget* parent)
    : QWidget(parent), system{system_} {
    const fs::path config_path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "profiles.json";
    manager = std::make_unique<Core::Cloud::Manager>(config_path);
    if (const Core::Cloud::Status loaded = manager->Load(); !loaded) {
        LOG_WARNING(Frontend, "cloud: cannot load backups: {}", loaded.message);
    }

    list = new QListWidget(this);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setContextMenuPolicy(Qt::CustomContextMenu);

    setup_button = new QPushButton(this);
    add_button = new QPushButton(this);
    remove_button = new QPushButton(this);
    hint = new QLabel(this);
    hint->setWordWrap(true);

    auto* buttons = new QVBoxLayout;
    buttons->addWidget(setup_button);
    buttons->addWidget(add_button);
    buttons->addWidget(remove_button);
    buttons->addStretch();

    auto* top = new QHBoxLayout;
    top->addWidget(list, 1);
    top->addLayout(buttons);

    auto* layout = new QVBoxLayout(this);
    layout->addLayout(top, 1);
    layout->addWidget(hint);

    connect(setup_button, &QPushButton::clicked, this, &ConfigureCloud::OpenSetupWizard);
    connect(add_button, &QPushButton::clicked, this, &ConfigureCloud::AddBackup);
    connect(remove_button, &QPushButton::clicked, this, &ConfigureCloud::RemoveSelected);
    connect(list, &QListWidget::itemSelectionChanged, this, &ConfigureCloud::UpdateControls);
    connect(list, &QListWidget::customContextMenuRequested, this, &ConfigureCloud::ShowContextMenu);

    RetranslateUI();
    Refresh();
}

ConfigureCloud::~ConfigureCloud() = default;

void ConfigureCloud::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }
    QWidget::changeEvent(event);
}

void ConfigureCloud::RetranslateUI() {
    setAccessibleName(tr("Cloud"));
    setup_button->setText(tr("Set up cloud saves…"));
    add_button->setText(tr("Add location…"));
    remove_button->setText(tr("Remove"));
    hint->setText(
        tr("Set up cloud saves walks through sharing a Switch profile or adding backup "
           "locations. Backup locations are this device's own saves: nobody plays from them and "
           "no lock is taken. Right-click one to edit it, or to turn on automatic backups when a "
           "game closes."));
    Refresh();
}

void ConfigureCloud::OpenSetupWizard() {
    CloudSetupWizard wizard{system, *manager, this};
    if (wizard.exec() == QDialog::Accepted) {
        Refresh();
        emit CloudConfigurationChanged();
    }
}

void ConfigureCloud::Refresh() {
    list->clear();
    for (const Core::Cloud::CloudBackup& backup : manager->Backups()) {
        QString text = QString::fromStdString(backup.name);
        text += QStringLiteral("  —  ");
        text += QString::fromUtf8(Core::Cloud::ProviderDisplayName(backup.provider.kind));
        const std::string where =
            backup.provider.path.empty() ? backup.provider.url : backup.provider.path;
        if (!where.empty()) {
            text += QStringLiteral(": ") + QString::fromStdString(where);
        }

        auto* item = new QListWidgetItem(text, list);
        item->setData(Qt::UserRole, QString::fromStdString(backup.id));
    }
    UpdateControls();
}

void ConfigureCloud::UpdateControls() {
    remove_button->setEnabled(list->currentItem() != nullptr);
}

void ConfigureCloud::AddBackup() {
    CloudBackupDialog dialog{this};
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const Core::Cloud::ProviderConfig provider = dialog.Config();
    Core::Cloud::CloudBackup backup{};
    const Core::Cloud::Status added = manager->AddBackup(provider, provider.name, backup);
    if (!added) {
        QMessageBox::warning(this, tr("Cloud"), QString::fromStdString(added.message));
        return;
    }
    Refresh();
}

void ConfigureCloud::ShowContextMenu(const QPoint& pos) {
    QListWidgetItem* item = list->itemAt(pos);
    if (item == nullptr) {
        return;
    }
    list->setCurrentItem(item);

    QMenu menu{this};
    QAction* edit = menu.addAction(tr("Edit…"));
    QAction* manage = menu.addAction(tr("Manage…"));
    menu.addSeparator();
    QAction* remove = menu.addAction(tr("Remove"));

    QAction* chosen = menu.exec(list->viewport()->mapToGlobal(pos));
    if (chosen == edit) {
        EditSelected();
    } else if (chosen == manage) {
        ManageSelected();
    } else if (chosen == remove) {
        RemoveSelected();
    }
}

void ConfigureCloud::EditSelected() {
    QListWidgetItem* item = list->currentItem();
    if (item == nullptr) {
        return;
    }
    const std::string id = item->data(Qt::UserRole).toString().toStdString();
    const auto backup = manager->FindBackup(id);
    if (!backup) {
        return;
    }

    CloudBackupDialog dialog{this};
    dialog.SetConfig(backup->provider);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    if (const Core::Cloud::Status updated =
            manager->UpdateBackup(id, dialog.Config(), backup->auto_backup);
        !updated) {
        QMessageBox::warning(this, tr("Cloud"), QString::fromStdString(updated.message));
    }
    Refresh();
}

void ConfigureCloud::ManageSelected() {
    QListWidgetItem* item = list->currentItem();
    if (item == nullptr) {
        return;
    }
    const std::string id = item->data(Qt::UserRole).toString().toStdString();
    const auto backup = manager->FindBackup(id);
    if (!backup) {
        return;
    }

    QDialog dialog{this};
    dialog.setWindowTitle(tr("Manage backup"));
    auto* auto_backup = new QCheckBox(tr("Back up automatically when a game closes"), &dialog);
    auto_backup->setChecked(backup->auto_backup);

    auto* explain = new QLabel(
        tr("With this on, the saves a game used are copied to \"%1\" as soon as it closes.")
            .arg(QString::fromStdString(backup->name)),
        &dialog);
    explain->setWordWrap(true);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(explain);
    layout->addWidget(auto_backup);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    if (const Core::Cloud::Status updated =
            manager->UpdateBackup(id, backup->provider, auto_backup->isChecked());
        !updated) {
        QMessageBox::warning(this, tr("Cloud"), QString::fromStdString(updated.message));
    }
    Refresh();
}

void ConfigureCloud::RemoveSelected() {
    QListWidgetItem* item = list->currentItem();
    if (item == nullptr) {
        return;
    }

    if (QMessageBox::question(this, tr("Remove backup location"),
                              tr("Remove \"%1\"? Nothing on the location is deleted.")
                                  .arg(item->text())) != QMessageBox::Yes) {
        return;
    }

    const std::string id = item->data(Qt::UserRole).toString().toStdString();
    if (const Core::Cloud::Status removed = manager->RemoveBackup(id); !removed) {
        QMessageBox::warning(this, tr("Cloud"), QString::fromStdString(removed.message));
    }
    Refresh();
}
