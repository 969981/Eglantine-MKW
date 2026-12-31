// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>

class CloudSetupWizardUiTest : public QObject {
    Q_OBJECT

private slots:
    void sharedFolderCreateAndJoin();
    void backupFolderAndRclone();
    void configureCloudHasWizardButton();
    void webdavFieldsStaySeparated();
    void sharedAndBackupTogether();
    void sftpSharedProfile();
    void webdavSharedProfile();
};
