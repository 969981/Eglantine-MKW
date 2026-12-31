// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <vector>

#include <QWidget>

#include "core/cloud/provider.h"

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;


class CloudProviderForm : public QWidget {
    Q_OBJECT

public:
    explicit CloudProviderForm(QWidget* parent = nullptr);

    [[nodiscard]] Core::Cloud::ProviderConfig Config() const;
    void SetConfig(const Core::Cloud::ProviderConfig& config);


    [[nodiscard]] bool IsReady(QString* reason = nullptr) const;

    [[nodiscard]] Core::Cloud::ProviderKind Kind() const;
    void SetKind(Core::Cloud::ProviderKind kind);
    void SetAllowedKinds(const std::vector<Core::Cloud::ProviderKind>& kinds);
    [[nodiscard]] bool IsLocalFolder() const;
    [[nodiscard]] QString FolderPath() const;

    void SetStatus(const QString& text);
    void ClearStatus();

signals:
    void Changed();

private:
    void BuildFolderPage();
    void BuildRclonePage();
    void BuildFtpPage();
    void BuildSftpPage();
    void BuildWebdavPage();
    void UpdateWebdavPreset();
    void BuildSmbPage();
    void AddPage(QWidget* page);
    void UpdatePage();
    void UpdatePortForKind();
    void UseSystemSshKey();

    QComboBox* kind_combo{};
    QWidget* pages_host{};
    class QVBoxLayout* pages_layout{};
    std::vector<QWidget*> pages;
    QLabel* status{};


    QLineEdit* folder_path{};

    QLineEdit* rclone_remote{};

    QLineEdit* ftp_name{};
    QLineEdit* ftp_url{};
    QSpinBox* ftp_port{};
    QLineEdit* ftp_user{};
    QLineEdit* ftp_password{};
    QCheckBox* ftp_anonymous{};

    QLineEdit* sftp_name{};
    QLineEdit* sftp_url{};
    QSpinBox* sftp_port{};
    QLineEdit* sftp_folder{};
    QLineEdit* sftp_user{};
    QLineEdit* sftp_password{};
    QRadioButton* sftp_password_login{};
    QRadioButton* sftp_key_login{};
    QPlainTextEdit* sftp_key{};
    QPushButton* sftp_system_key{};

    QString kept_key_hint;
    std::string kept_key;

    QFormLayout* dav_layout{};
    QComboBox* dav_preset{};
    QLineEdit* dav_name{};
    QLineEdit* dav_url{};
    QLineEdit* dav_server{};
    QLineEdit* dav_folder{};
    QLineEdit* dav_user{};
    QLineEdit* dav_password{};
    QCheckBox* dav_insecure{};

    QLineEdit* smb_name{};
    QLineEdit* smb_url{};
    QSpinBox* smb_port{};
    QLineEdit* smb_share{};
    QComboBox* smb_login{};
    QLineEdit* smb_user{};
    QLineEdit* smb_domain{};
    QLineEdit* smb_password{};
};
