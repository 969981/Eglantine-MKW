// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/cloud_provider_form.h"

#include <array>

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QUrl>
#include <QVBoxLayout>

using Core::Cloud::ProviderAuth;
using Core::Cloud::ProviderConfig;
using Core::Cloud::ProviderKind;

namespace {
QLineEdit* MakeSecret(QWidget* parent) {
    auto* edit = new QLineEdit(parent);
    edit->setEchoMode(QLineEdit::Password);
    return edit;
}

QSpinBox* MakePort(QWidget* parent, u16 fallback) {
    auto* spin = new QSpinBox(parent);
    spin->setRange(1, 65535);
    spin->setValue(fallback);
    return spin;
}

}

CloudProviderForm::CloudProviderForm(QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    kind_combo = new QComboBox(this);
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Folder)),
                        static_cast<int>(ProviderKind::Folder));
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Rclone)),
                        static_cast<int>(ProviderKind::Rclone));
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Ftp)),
                        static_cast<int>(ProviderKind::Ftp));
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Sftp)),
                        static_cast<int>(ProviderKind::Sftp));
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Webdav)),
                        static_cast<int>(ProviderKind::Webdav));
    kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(ProviderKind::Smb)),
                        static_cast<int>(ProviderKind::Smb));

    pages_host = new QWidget(this);
    pages_layout = new QVBoxLayout(pages_host);
    pages_layout->setContentsMargins(0, 0, 0, 0);
    pages_layout->setSpacing(0);
    BuildFolderPage();
    BuildRclonePage();
    BuildFtpPage();
    BuildSftpPage();
    BuildWebdavPage();
    BuildSmbPage();

    status = new QLabel(this);
    status->setWordWrap(true);

    layout->addWidget(kind_combo);
    layout->addWidget(pages_host);
    layout->addWidget(status);
    layout->addStretch(1);

    connect(kind_combo, &QComboBox::currentIndexChanged, this, [this] {
        UpdatePage();
        UpdatePortForKind();
        emit Changed();
    });

    UpdatePage();
}

void CloudProviderForm::BuildFolderPage() {
    auto* page = new QWidget(this);
    auto* layout = new QFormLayout(page);

    folder_path = new QLineEdit(page);
    folder_path->setReadOnly(true);
    folder_path->setPlaceholderText(tr("Pick the folder that holds the shared profile"));

    auto* browse = new QPushButton(tr("Choose…"), page);
    auto* clear = new QPushButton(tr("Clear"), page);

    auto* row = new QWidget(page);
    auto* row_layout = new QHBoxLayout(row);
    row_layout->setContentsMargins(0, 0, 0, 0);
    row_layout->addWidget(folder_path, 1);
    row_layout->addWidget(browse);
    row_layout->addWidget(clear);

    layout->addRow(tr("Folder"), row);

    connect(browse, &QPushButton::clicked, this, [this] {
        const QString chosen = QFileDialog::getExistingDirectory(
            this, tr("Choose cloud folder"), QString(),
            QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
        if (!chosen.isEmpty()) {
            folder_path->setText(chosen);
            emit Changed();
        }
    });
    connect(clear, &QPushButton::clicked, this, [this] {
        folder_path->clear();
        emit Changed();
    });
    connect(folder_path, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);

    AddPage(page);
}

void CloudProviderForm::BuildRclonePage() {
    auto* page = new QWidget(this);
    auto* layout = new QFormLayout(page);

    rclone_remote = new QLineEdit(page);
    rclone_remote->setPlaceholderText(QStringLiteral("dropbox:eglantine/chaos"));

    layout->addRow(tr("Remote"), rclone_remote);

    auto* hint = new QLabel(
        tr("An rclone remote and folder, such as \"dropbox:eglantine/chaos\". rclone must be "
           "installed and already logged in for that remote."),
        page);
    hint->setWordWrap(true);
    layout->addRow(hint);

    connect(rclone_remote, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);
    AddPage(page);
}

void CloudProviderForm::BuildFtpPage() {
    auto* page = new QWidget(this);
    auto* layout = new QFormLayout(page);

    ftp_name = new QLineEdit(page);
    ftp_name->setPlaceholderText(tr("My NAS"));
    ftp_url = new QLineEdit(page);
    ftp_url->setPlaceholderText(QStringLiteral("ftp.example.com"));
    ftp_port = MakePort(page, Core::Cloud::DefaultPort(ProviderKind::Ftp));
    ftp_user = new QLineEdit(page);
    ftp_password = MakeSecret(page);
    ftp_anonymous = new QCheckBox(tr("Anonymous login"), page);

    layout->addRow(tr("Name"), ftp_name);
    layout->addRow(tr("URL"), ftp_url);
    layout->addRow(tr("Port"), ftp_port);
    layout->addRow(tr("Username"), ftp_user);
    layout->addRow(tr("Password"), ftp_password);
    layout->addRow(QString(), ftp_anonymous);

    connect(ftp_anonymous, &QCheckBox::toggled, this, [this](bool on) {
        ftp_user->setEnabled(!on);
        ftp_password->setEnabled(!on);
        emit Changed();
    });
    for (QLineEdit* edit : {ftp_name, ftp_url, ftp_user, ftp_password}) {
        connect(edit, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);
    }
    connect(ftp_port, &QSpinBox::valueChanged, this, &CloudProviderForm::Changed);

    AddPage(page);
}

void CloudProviderForm::BuildSftpPage() {
    auto* page = new QWidget(this);
    auto* layout = new QFormLayout(page);

    sftp_name = new QLineEdit(page);
    sftp_name->setObjectName(QStringLiteral("sftpName"));
    sftp_name->setPlaceholderText(tr("My server"));
    sftp_url = new QLineEdit(page);
    sftp_url->setObjectName(QStringLiteral("sftpUrl"));
    sftp_url->setPlaceholderText(QStringLiteral("ssh.example.com"));
    sftp_port = MakePort(page, Core::Cloud::DefaultPort(ProviderKind::Sftp));
    sftp_port->setObjectName(QStringLiteral("sftpPort"));
    sftp_folder = new QLineEdit(page);
    sftp_folder->setObjectName(QStringLiteral("sftpFolder"));
    sftp_folder->setPlaceholderText(tr("Empty for the login's home folder"));
    sftp_user = new QLineEdit(page);
    sftp_user->setObjectName(QStringLiteral("sftpUser"));

    sftp_password_login = new QRadioButton(tr("Password login"), page);
    sftp_password_login->setChecked(true);
    sftp_key_login = new QRadioButton(tr("Public key login"), page);
    sftp_password = MakeSecret(page);
    sftp_password->setObjectName(QStringLiteral("sftpPassword"));

    sftp_key = new QPlainTextEdit(page);
    sftp_key->setObjectName(QStringLiteral("sftpKey"));
    sftp_key->setPlaceholderText(tr("Paste an OpenSSH or PEM private key"));
    sftp_key->setFixedHeight(96);
    sftp_system_key = new QPushButton(tr("Use system SSH key"), page);
    sftp_system_key->setObjectName(QStringLiteral("sftpUseKey"));

    auto* key_row = new QWidget(page);
    auto* key_layout = new QHBoxLayout(key_row);
    key_layout->setContentsMargins(0, 0, 0, 0);
    key_layout->addWidget(sftp_key, 1);
    key_layout->addWidget(sftp_system_key, 0, Qt::AlignTop);

    layout->addRow(tr("Name"), sftp_name);
    layout->addRow(tr("URL"), sftp_url);
    layout->addRow(tr("Port"), sftp_port);
    layout->addRow(tr("Folder"), sftp_folder);
    layout->addRow(tr("Username"), sftp_user);
    layout->addRow(sftp_password_login, sftp_password);
    layout->addRow(sftp_key_login, key_row);

    connect(sftp_system_key, &QPushButton::clicked, this, &CloudProviderForm::UseSystemSshKey);
    connect(sftp_key_login, &QRadioButton::toggled, this, [this](bool on) {
        sftp_key->setEnabled(on);
        sftp_system_key->setEnabled(on);
        sftp_password->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password);
        sftp_password->setPlaceholderText(on ? tr("Key passphrase, if any") : QString());
        emit Changed();
    });
    for (QLineEdit* edit : {sftp_name, sftp_url, sftp_folder, sftp_user, sftp_password}) {
        connect(edit, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);
    }
    connect(sftp_port, &QSpinBox::valueChanged, this, &CloudProviderForm::Changed);
    connect(sftp_key, &QPlainTextEdit::textChanged, this, [this] {
        if (!sftp_key->toPlainText().isEmpty()) {
            kept_key.clear();
            kept_key_hint.clear();
        }
        emit Changed();
    });

    AddPage(page);
}

void CloudProviderForm::BuildWebdavPage() {
    auto* page = new QWidget(this);
    dav_layout = new QFormLayout(page);

    dav_preset = new QComboBox(page);
    dav_preset->setObjectName(QStringLiteral("davPreset"));
    dav_preset->addItem(tr("Nextcloud"));
    dav_preset->addItem(tr("Custom WebDAV"));

    dav_name = new QLineEdit(page);
    dav_name->setObjectName(QStringLiteral("davName"));
    dav_name->setPlaceholderText(tr("Nextcloud"));

    dav_server = new QLineEdit(page);
    dav_server->setObjectName(QStringLiteral("davServer"));
    dav_server->setPlaceholderText(QStringLiteral("https://cloud.example.com"));

    dav_folder = new QLineEdit(page);
    dav_folder->setObjectName(QStringLiteral("davFolder"));
    dav_folder->setPlaceholderText(QStringLiteral("eglantine/saves"));

    dav_url = new QLineEdit(page);
    dav_url->setObjectName(QStringLiteral("davUrl"));
    dav_url->setPlaceholderText(
        QStringLiteral("https://cloud.example.com/remote.php/dav/files/me/eglantine/saves"));

    dav_user = new QLineEdit(page);
    dav_user->setObjectName(QStringLiteral("davUser"));
    dav_password = MakeSecret(page);
    dav_password->setObjectName(QStringLiteral("davPassword"));
    dav_insecure = new QCheckBox(tr("Allow insecure server connection"), page);

    dav_layout->addRow(tr("Preset"), dav_preset);
    dav_layout->addRow(tr("Name"), dav_name);
    dav_layout->addRow(tr("Server"), dav_server);
    dav_layout->addRow(tr("Folder"), dav_folder);
    dav_layout->addRow(tr("URL (including folder)"), dav_url);
    dav_layout->addRow(tr("Username"), dav_user);
    dav_layout->addRow(tr("Password"), dav_password);
    dav_layout->addRow(QString(), dav_insecure);

    connect(dav_preset, &QComboBox::currentIndexChanged, this, [this] {
        UpdateWebdavPreset();
        emit Changed();
    });
    for (QLineEdit* edit : {dav_name, dav_url, dav_server, dav_folder, dav_user, dav_password}) {
        connect(edit, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);
    }
    connect(dav_insecure, &QCheckBox::toggled, this, &CloudProviderForm::Changed);

    UpdateWebdavPreset();
    AddPage(page);
}

void CloudProviderForm::UpdateWebdavPreset() {
    if (dav_layout == nullptr || dav_preset == nullptr) {
        return;
    }
    const bool nextcloud = dav_preset->currentIndex() == 0;
    dav_layout->setRowVisible(dav_server, nextcloud);
    dav_layout->setRowVisible(dav_folder, nextcloud);
    dav_layout->setRowVisible(dav_url, !nextcloud);
}

void CloudProviderForm::BuildSmbPage() {
    auto* page = new QWidget(this);
    auto* layout = new QFormLayout(page);

    smb_name = new QLineEdit(page);
    smb_name->setPlaceholderText(tr("Office NAS"));
    smb_url = new QLineEdit(page);
    smb_url->setPlaceholderText(QStringLiteral("nas.local"));
    smb_port = MakePort(page, Core::Cloud::DefaultPort(ProviderKind::Smb));
    smb_share = new QLineEdit(page);
    smb_share->setPlaceholderText(QStringLiteral("eglantine"));

    smb_login = new QComboBox(page);
    smb_login->addItem(tr("Password"));
    smb_login->addItem(tr("Guest"));
    smb_login->addItem(tr("Anonymous"));

    smb_user = new QLineEdit(page);
    smb_domain = new QLineEdit(page);
    smb_domain->setPlaceholderText(tr("WORKGROUP"));
    smb_password = MakeSecret(page);

    layout->addRow(tr("Name"), smb_name);
    layout->addRow(tr("URL"), smb_url);
    layout->addRow(tr("Port"), smb_port);
    layout->addRow(tr("Shared dir"), smb_share);
    layout->addRow(tr("Login"), smb_login);
    layout->addRow(tr("Username"), smb_user);
    layout->addRow(tr("Domain"), smb_domain);
    layout->addRow(tr("Password"), smb_password);

    connect(smb_login, &QComboBox::currentIndexChanged, this, [this](int index) {
        const bool password_login = index == 0;
        smb_user->setEnabled(password_login);
        smb_domain->setEnabled(password_login);
        smb_password->setEnabled(password_login);
        emit Changed();
    });
    for (QLineEdit* edit : {smb_name, smb_url, smb_share, smb_user, smb_domain, smb_password}) {
        connect(edit, &QLineEdit::textChanged, this, &CloudProviderForm::Changed);
    }
    connect(smb_port, &QSpinBox::valueChanged, this, &CloudProviderForm::Changed);

    AddPage(page);
}

void CloudProviderForm::AddPage(QWidget* page) {
    page->hide();
    pages_layout->addWidget(page);
    pages.push_back(page);
}

void CloudProviderForm::UpdatePage() {
    const int kind = static_cast<int>(Kind());
    for (std::size_t i = 0; i < pages.size(); ++i) {
        pages[i]->setVisible(static_cast<int>(i) == kind);
    }

    if (kind >= 0 && kind < static_cast<int>(pages.size())) {
        if (QLayout* layout = pages[static_cast<size_t>(kind)]->layout(); layout != nullptr) {
            layout->activate();
        }
    }
    if (pages_layout != nullptr) {
        pages_layout->activate();
    }
    pages_host->updateGeometry();
    updateGeometry();
}

void CloudProviderForm::UpdatePortForKind() {

    const u16 fallback = Core::Cloud::DefaultPort(Kind());
    if (fallback == 0) {
        return;
    }
    for (QSpinBox* spin : {ftp_port, sftp_port, smb_port}) {
        if (spin != nullptr && spin->value() == 0) {
            spin->setValue(fallback);
        }
    }
}

void CloudProviderForm::UseSystemSshKey() {
    const QString home = QDir::homePath();
    for (const QString& candidate :
         {QStringLiteral("id_ed25519"), QStringLiteral("id_rsa"), QStringLiteral("id_ecdsa")}) {
        const QString path = home + QStringLiteral("/.ssh/") + candidate;
        QFile file{path};
        if (!file.exists() || !file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            continue;
        }


        kept_key = QString::fromUtf8(file.readAll()).toStdString();
        kept_key_hint = tr("Using %1").arg(path);
        sftp_key->clear();
        sftp_key->setPlaceholderText(kept_key_hint);
        sftp_key_login->setChecked(true);
        SetStatus(tr("Using the SSH key at %1.").arg(path));
        emit Changed();
        return;
    }

    SetStatus(tr("No SSH key found in ~/.ssh (id_ed25519, id_rsa or id_ecdsa)."));
}

Core::Cloud::ProviderKind CloudProviderForm::Kind() const {
    const int data = kind_combo->currentData().toInt();
    if (data < static_cast<int>(ProviderKind::Folder) ||
        data > static_cast<int>(ProviderKind::Smb)) {
        return ProviderKind::Folder;
    }
    return static_cast<ProviderKind>(data);
}

void CloudProviderForm::SetKind(ProviderKind kind) {
    const int index = kind_combo->findData(static_cast<int>(kind));
    if (index >= 0) {
        kind_combo->setCurrentIndex(index);
    }
}

void CloudProviderForm::SetAllowedKinds(const std::vector<ProviderKind>& kinds) {
    if (kinds.empty()) {
        return;
    }
    const ProviderKind current = Kind();
    {
        const QSignalBlocker blocker{kind_combo};
        kind_combo->clear();
        for (const ProviderKind kind : kinds) {
            kind_combo->addItem(QString::fromUtf8(Core::Cloud::ProviderDisplayName(kind)),
                                static_cast<int>(kind));
        }
        const int restored = kind_combo->findData(static_cast<int>(current));
        kind_combo->setCurrentIndex(restored >= 0 ? restored : 0);
    }
    UpdatePage();
    UpdatePortForKind();
    emit Changed();
}

bool CloudProviderForm::IsLocalFolder() const {
    return Kind() == ProviderKind::Folder;
}

QString CloudProviderForm::FolderPath() const {
    return folder_path->text();
}

void CloudProviderForm::SetStatus(const QString& text) {
    status->setText(text);
}

void CloudProviderForm::ClearStatus() {
    status->clear();
}

ProviderConfig CloudProviderForm::Config() const {
    ProviderConfig config{};
    config.kind = Kind();
    switch (config.kind) {
    case ProviderKind::Folder:
        config.name = tr("Folder").toStdString();
        config.path = folder_path->text().toStdString();
        config.auth = ProviderAuth::None;
        break;
    case ProviderKind::Rclone:
        config.name = tr("rclone").toStdString();
        config.path = rclone_remote->text().trimmed().toStdString();
        config.auth = ProviderAuth::None;
        break;
    case ProviderKind::Ftp:
        config.name = ftp_name->text().trimmed().toStdString();
        config.url = ftp_url->text().trimmed().toStdString();
        config.port = static_cast<u16>(ftp_port->value());
        config.auth = ftp_anonymous->isChecked() ? ProviderAuth::Anonymous
                                                 : ProviderAuth::Password;
        config.username =
            config.auth == ProviderAuth::Password ? ftp_user->text().toStdString() : "";
        config.password =
            config.auth == ProviderAuth::Password ? ftp_password->text().toStdString() : "";
        break;
    case ProviderKind::Sftp:
        config.name = sftp_name->text().trimmed().toStdString();
        config.url = sftp_url->text().trimmed().toStdString();
        config.port = static_cast<u16>(sftp_port->value());
        config.path = sftp_folder->text().trimmed().toStdString();
        config.auth =
            sftp_key_login->isChecked() ? ProviderAuth::PublicKey : ProviderAuth::Password;
        config.username = sftp_user->text().toStdString();
        if (config.auth == ProviderAuth::PublicKey) {
            const QString typed = sftp_key->toPlainText();
            config.private_key = typed.trimmed().isEmpty() ? kept_key : typed.toStdString();
            config.key_passphrase = sftp_password->text().toStdString();
        } else {
            config.password = sftp_password->text().toStdString();
        }
        break;
    case ProviderKind::Webdav: {
        const bool nextcloud = dav_preset->currentIndex() == 0;
        config.name = dav_name->text().trimmed().toStdString();
        if (nextcloud) {
            QString server = dav_server->text().trimmed();
            if (!server.contains(QStringLiteral("://"))) {
                server.prepend(QStringLiteral("https://"));
            }
            while (server.endsWith(QLatin1Char('/'))) {
                server.chop(1);
            }
            QStringList folder_parts;
            for (const QString& part : dav_folder->text().trimmed().split(
                     QLatin1Char('/'), Qt::SkipEmptyParts)) {
                folder_parts.push_back(QString::fromLatin1(QUrl::toPercentEncoding(part)));
            }
            QString url = server + QStringLiteral("/remote.php/dav/files/") +
                          QString::fromLatin1(QUrl::toPercentEncoding(dav_user->text()));
            if (!folder_parts.isEmpty()) {
                url += QLatin1Char('/') + folder_parts.join(QLatin1Char('/'));
            }
            config.url = url.toStdString();
            if (config.name.empty()) {
                config.name = "Nextcloud";
            }
        } else {
            config.url = dav_url->text().trimmed().toStdString();
        }
        config.username = dav_user->text().toStdString();
        config.password = dav_password->text().toStdString();
        config.auth = config.username.empty() ? ProviderAuth::Anonymous : ProviderAuth::Password;
        config.allow_insecure = dav_insecure->isChecked();
        break;
    }
    case ProviderKind::Smb:
        config.name = smb_name->text().trimmed().toStdString();
        config.url = smb_url->text().trimmed().toStdString();
        config.port = static_cast<u16>(smb_port->value());
        config.path = smb_share->text().trimmed().toStdString();
        switch (smb_login->currentIndex()) {
        case 1:
            config.auth = ProviderAuth::Guest;
            break;
        case 2:
            config.auth = ProviderAuth::Anonymous;
            break;
        default:
            config.auth = ProviderAuth::Password;
            config.username = smb_user->text().toStdString();
            config.domain = smb_domain->text().toStdString();
            config.password = smb_password->text().toStdString();
            break;
        }
        break;
    }

    if (config.name.empty()) {
        config.name = Core::Cloud::ProviderDisplayName(config.kind);
    }
    return config;
}

void CloudProviderForm::SetConfig(const ProviderConfig& config) {
    const int index = kind_combo->findData(static_cast<int>(config.kind));
    if (index >= 0) {
        kind_combo->setCurrentIndex(index);
    }

    switch (config.kind) {
    case ProviderKind::Folder:
        folder_path->setText(QString::fromStdString(config.path));
        break;
    case ProviderKind::Rclone:
        rclone_remote->setText(QString::fromStdString(config.path));
        break;
    case ProviderKind::Ftp:
        ftp_name->setText(QString::fromStdString(config.name));
        ftp_url->setText(QString::fromStdString(config.url));
        ftp_port->setValue(config.EffectivePort());
        ftp_user->setText(QString::fromStdString(config.username));
        ftp_password->setText(QString::fromStdString(config.password));
        ftp_anonymous->setChecked(config.auth == ProviderAuth::Anonymous);
        break;
    case ProviderKind::Sftp:
        sftp_name->setText(QString::fromStdString(config.name));
        sftp_url->setText(QString::fromStdString(config.url));
        sftp_port->setValue(config.EffectivePort());
        sftp_folder->setText(QString::fromStdString(config.path));
        sftp_user->setText(QString::fromStdString(config.username));
        sftp_password->setText(QString::fromStdString(
            config.auth == ProviderAuth::PublicKey ? config.key_passphrase : config.password));
        sftp_key_login->setChecked(config.auth == ProviderAuth::PublicKey);
        sftp_password_login->setChecked(config.auth != ProviderAuth::PublicKey);

        kept_key = config.private_key;
        kept_key_hint = config.private_key.empty()
                            ? QString()
                            : tr("Stored key - paste a new key to replace it");
        sftp_key->clear();
        sftp_key->setPlaceholderText(kept_key_hint.isEmpty()
                                         ? tr("Paste an OpenSSH or PEM private key")
                                         : kept_key_hint);
        break;
    case ProviderKind::Webdav: {
        dav_name->setText(QString::fromStdString(config.name));
        dav_user->setText(QString::fromStdString(config.username));
        dav_password->setText(QString::fromStdString(config.password));
        dav_insecure->setChecked(config.allow_insecure);
        const QString url = QString::fromStdString(config.url);
        const QString marker = QStringLiteral("/remote.php/dav/files/");
        const int marker_index = url.indexOf(marker);
        bool nextcloud = false;
        if (marker_index >= 0) {
            const QString rest = url.mid(marker_index + marker.size()).section(QLatin1Char('?'), 0, 0);
            const int slash = rest.indexOf(QLatin1Char('/'));
            const QString encoded_user = slash < 0 ? rest : rest.left(slash);
            const QString folder = slash < 0 ? QString{} : rest.mid(slash + 1);
            if (!encoded_user.isEmpty()) {
                nextcloud = true;
                dav_server->setText(url.left(marker_index));
                dav_folder->setText(
                    QUrl::fromPercentEncoding(folder.toUtf8()));
                if (config.username.empty()) {
                    dav_user->setText(QUrl::fromPercentEncoding(encoded_user.toUtf8()));
                }
            }
        }
        if (nextcloud) {
            dav_preset->setCurrentIndex(0);
        } else {
            dav_preset->setCurrentIndex(1);
            dav_url->setText(url);
        }
        UpdateWebdavPreset();
        break;
    }
    case ProviderKind::Smb:
        smb_name->setText(QString::fromStdString(config.name));
        smb_url->setText(QString::fromStdString(config.url));
        smb_port->setValue(config.EffectivePort());
        smb_share->setText(QString::fromStdString(config.path));
        smb_login->setCurrentIndex(config.auth == ProviderAuth::Password    ? 0
                                   : config.auth == ProviderAuth::Guest     ? 1
                                                                            : 2);
        smb_user->setText(QString::fromStdString(config.username));
        smb_domain->setText(QString::fromStdString(config.domain));
        smb_password->setText(QString::fromStdString(config.password));
        break;
    }
    UpdatePage();
}

bool CloudProviderForm::IsReady(QString* reason) const {
    const auto fail = [reason](const QString& message) {
        if (reason != nullptr) {
            *reason = message;
        }
        return false;
    };

    switch (Kind()) {
    case ProviderKind::Folder:
        if (folder_path->text().isEmpty()) {
            return fail(tr("Choose the folder that holds the shared profile."));
        }
        return true;
    case ProviderKind::Rclone:
        if (rclone_remote->text().trimmed().isEmpty()) {
            return fail(tr("Enter the rclone remote, for example dropbox:eglantine."));
        }
        return true;
    case ProviderKind::Ftp:
        if (ftp_url->text().trimmed().isEmpty()) {
            return fail(tr("Enter the FTP server address."));
        }
        if (!ftp_anonymous->isChecked() && ftp_user->text().isEmpty()) {
            return fail(tr("Enter a username, or turn on anonymous login."));
        }
        return true;
    case ProviderKind::Sftp:
        if (sftp_url->text().trimmed().isEmpty()) {
            return fail(tr("Enter the SFTP server address."));
        }
        if (sftp_user->text().isEmpty()) {
            return fail(tr("Enter the SFTP username."));
        }
        if (sftp_key_login->isChecked() && sftp_key->toPlainText().trimmed().isEmpty() &&
            kept_key.empty()) {
            return fail(tr("Paste a private key, or use the system SSH key."));
        }
        if (!sftp_key_login->isChecked() && sftp_password->text().isEmpty()) {
            return fail(tr("Enter the SFTP password."));
        }
        return true;
    case ProviderKind::Webdav:
        if (dav_preset->currentIndex() == 0) {
            if (dav_server->text().trimmed().isEmpty()) {
                return fail(tr("Enter your Nextcloud server address."));
            }
            if (dav_user->text().trimmed().isEmpty()) {
                return fail(tr("Enter your Nextcloud username."));
            }
            if (dav_password->text().isEmpty()) {
                return fail(tr("Enter your Nextcloud password or app password."));
            }
            return true;
        }
        if (dav_url->text().trimmed().isEmpty()) {
            return fail(tr("Enter the WebDAV URL, including the folder path."));
        }
        return true;
    case ProviderKind::Smb:
        if (smb_url->text().trimmed().isEmpty()) {
            return fail(tr("Enter the SMB server address."));
        }
        if (smb_share->text().trimmed().isEmpty()) {
            return fail(tr("Enter the shared folder name."));
        }
        if (smb_login->currentIndex() == 0 && smb_user->text().isEmpty()) {
            return fail(tr("Enter the SMB username, or choose Guest or Anonymous."));
        }
        return true;
    }
    return true;
}
