// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/cloud_backup_dialog.h"

#include <QDialogButtonBox>
#include <QMessageBox>
#include <QVBoxLayout>

#include "yuzu/configuration/cloud_provider_form.h"

CloudBackupDialog::CloudBackupDialog(QWidget* parent) : QDialog(parent) {
    setWindowTitle(tr("Backup location"));
    setMinimumWidth(540);

    form = new CloudProviderForm(this);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(form);
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &CloudBackupDialog::Accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void CloudBackupDialog::SetConfig(const Core::Cloud::ProviderConfig& config) {
    form->SetConfig(config);
}

Core::Cloud::ProviderConfig CloudBackupDialog::Config() const {
    return form->Config();
}

void CloudBackupDialog::Accept() {
    QString reason;
    if (!form->IsReady(&reason)) {
        QMessageBox::warning(this, tr("Backup location"), reason);
        return;
    }
    accept();
}
