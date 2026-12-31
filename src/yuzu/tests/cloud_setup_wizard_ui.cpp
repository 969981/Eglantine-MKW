// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cloud_setup_wizard_ui.h"

#include <filesystem>
#include <fstream>
#include <memory>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include "common/fs/path_util.h"
#include "common/uuid.h"
#include "core/cloud/config.h"
#include "core/cloud/manager.h"
#include "core/cloud/provider.h"
#include "core/core.h"
#include "core/hle/service/acc.h"
#include "yuzu/configuration/cloud_provider_form.h"
#include "yuzu/configuration/cloud_setup_wizard.h"
#include "yuzu/configuration/configure_cloud.h"

namespace {
namespace fs = std::filesystem;
using namespace Core::Cloud;

struct TempDir {
    fs::path path;
    TempDir() {
        static u64 counter = 0;
        path = fs::temp_directory_path() /
               ("eglantine-wizard-test-" + std::to_string(++counter) + "-" +
                std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

fs::path CloudConfigPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "profiles.json";
}

void ResetCloud() {
    std::error_code ignored;
    fs::remove_all(CloudConfigPath().parent_path(), ignored);
    fs::create_directories(CloudConfigPath().parent_path());
}

void ResetNand() {
    const fs::path nand = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    std::error_code ignored;
    fs::remove_all(nand, ignored);
    fs::create_directories(nand);
}

void AcceptMessageBox() {
    QTimer::singleShot(50, [] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (box != nullptr) {
            if (QAbstractButton* button = box->button(QMessageBox::Ok); button != nullptr) {
                button->click();
            } else if (!box->buttons().isEmpty()) {
                box->buttons().front()->click();
            }
        }
    });
}

void ClickNext(CloudSetupWizard& wizard) {
    auto* next = wizard.findChild<QPushButton*>(QStringLiteral("cloudWizardNext"));
    QVERIFY(next != nullptr);
    next->click();
    QCoreApplication::processEvents();
}

ProviderConfig FolderConfig(const fs::path& path) {
    ProviderConfig config{};
    config.kind = ProviderKind::Folder;
    config.path = path.string();
    return config;
}

ProviderConfig RclonePathConfig(const fs::path& path) {
    ProviderConfig config{};
    config.kind = ProviderKind::Rclone;
    config.name = "Local rclone";
    config.path = path.string();
    return config;
}

template <typename T>
T* VisibleChild(QWidget& parent, const char* name = nullptr) {
    const auto children = name == nullptr
                              ? parent.findChildren<T*>()
                              : parent.findChildren<T*>(QString::fromLatin1(name));
    for (T* candidate : children) {
        if (candidate->isVisible()) {
            return candidate;
        }
    }
    return nullptr;
}

void PrepareConnection(CloudSetupWizard& wizard, const ProviderConfig& config) {
    CloudProviderForm* provider = VisibleChild<CloudProviderForm>(wizard);
    QVERIFY(provider != nullptr);
    provider->SetConfig(config);
    QPushButton* test =
        VisibleChild<QPushButton>(wizard, "cloudWizardTestConnection");
    QVERIFY(test != nullptr);
    test->click();
    QCoreApplication::processEvents();
    QLabel* status = VisibleChild<QLabel>(wizard, "cloudWizardConnectionStatus");
    QVERIFY(status != nullptr);
    QVERIFY2(status->text().contains(QStringLiteral("Connected")),
             qPrintable(status->text()));
}
}

void CloudSetupWizardUiTest::sharedFolderCreateAndJoin() {
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());

    TempDir shared;
    QWidget host;

    CloudSetupWizard create_dialog{system, cloud, &host};
    create_dialog.show();
    QCoreApplication::processEvents();
    auto* form = create_dialog.findChild<CloudProviderForm*>();
    QVERIFY(form != nullptr);
    QCOMPARE(static_cast<int>(form->Kind()), static_cast<int>(ProviderKind::Folder));
    ClickNext(create_dialog);
    PrepareConnection(create_dialog, FolderConfig(shared.path));
    ClickNext(create_dialog);

    auto* profile_name =
        create_dialog.findChild<QLineEdit*>(QStringLiteral("cloudWizardProfileName"));
    QVERIFY(profile_name != nullptr);
    auto* next = create_dialog.findChild<QPushButton*>(QStringLiteral("cloudWizardNext"));
    QVERIFY(next != nullptr);
    QVERIFY(!next->isEnabled());
    profile_name->setText(QStringLiteral("Wizard Shared"));
    QVERIFY(next->isEnabled());
    AcceptMessageBox();
    ClickNext(create_dialog);
    QCOMPARE(create_dialog.result(), QDialog::Accepted);
    QVERIFY(fs::exists(shared.path / "profile.json"));
    QCOMPARE(cloud.Config().profiles.size(), 1);
    const CloudProfileLink link = cloud.Config().profiles.front();
    QCOMPARE(link.provider.kind, ProviderKind::Folder);
    QCOMPARE(QString::fromStdString(link.name), QStringLiteral("Wizard Shared"));

    auto& profiles = system.GetProfileManager();
    const Common::UUID account{link.account_uuid};
    QVERIFY(profiles.UserExists(account));
    QCOMPARE(profiles.GetUserCount(), 2);

    CloudSetupWizard join_dialog{system, cloud, &host};
    join_dialog.show();
    QCoreApplication::processEvents();
    ClickNext(join_dialog);
    PrepareConnection(join_dialog, FolderConfig(shared.path));
    auto* status = VisibleChild<QLabel>(join_dialog, "cloudWizardConnectionStatus");
    QVERIFY(status != nullptr);
    QVERIFY2(status->text().contains(QStringLiteral("Found shared profile")),
             qPrintable(status->text()));
    QVERIFY2(status->text().contains(QStringLiteral("Wizard Shared")),
             qPrintable(status->text()));
    ClickNext(join_dialog);
    auto* join_name = join_dialog.findChild<QLineEdit*>(QStringLiteral("cloudWizardProfileName"));
    QVERIFY(join_name != nullptr);
    QCOMPARE(join_name->text(), QStringLiteral("Wizard Shared"));
    QVERIFY(join_name->isReadOnly());
    AcceptMessageBox();
    ClickNext(join_dialog);
    QCOMPARE(join_dialog.result(), QDialog::Accepted);
    QCOMPARE(cloud.Config().profiles.size(), 1);
    QCOMPARE(profiles.GetUserCount(), 2);
}

void CloudSetupWizardUiTest::backupFolderAndRclone() {
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());
    TempDir folder_backup;
    TempDir rclone_backup;
    QWidget host;

    {
        CloudSetupWizard wizard{system, cloud, &host};
        wizard.show();
        QCoreApplication::processEvents();
        auto* shared = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardSharedProfile"));
        QVERIFY(shared != nullptr);
        shared->setChecked(false);
        auto* backup = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardBackup"));
        QVERIFY(backup != nullptr);
        backup->setChecked(true);
        ClickNext(wizard);
        auto* test = VisibleChild<QPushButton>(wizard, "cloudWizardTestConnection");
        QVERIFY(test != nullptr);
        test->click();
        QCoreApplication::processEvents();
        auto* status = VisibleChild<QLabel>(wizard, "cloudWizardConnectionStatus");
        QVERIFY(status != nullptr);
        QVERIFY(!status->text().contains(QStringLiteral("Connected")));
        PrepareConnection(wizard, FolderConfig(folder_backup.path));
        ClickNext(wizard);
        auto* name = wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardBackupName"));
        QVERIFY(name != nullptr);
        QCOMPARE(name->text(), QStringLiteral("Cloud backup"));
        auto* auto_backup =
            wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardAutoBackup"));
        QVERIFY(auto_backup != nullptr);
        QVERIFY(auto_backup->isChecked());
        name->setText(QStringLiteral("Wizard Backup"));
        AcceptMessageBox();
        ClickNext(wizard);
        QCOMPARE(wizard.result(), QDialog::Accepted);
    }
    QCOMPARE(cloud.Backups().size(), 1);
    const CloudBackup first_backup = cloud.Backups().front();
    QCOMPARE(QString::fromStdString(first_backup.name), QStringLiteral("Wizard Backup"));
    QCOMPARE(first_backup.provider.kind, ProviderKind::Folder);
    QVERIFY(first_backup.auto_backup);

    {
        CloudSetupWizard wizard{system, cloud, &host};
        wizard.show();
        QCoreApplication::processEvents();
        auto* shared = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardSharedProfile"));
        QVERIFY(shared != nullptr);
        shared->setChecked(false);
        auto* backup = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardBackup"));
        QVERIFY(backup != nullptr);
        backup->setChecked(true);
        ClickNext(wizard);
        PrepareConnection(wizard, RclonePathConfig(rclone_backup.path));
        ClickNext(wizard);
        auto* name = wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardBackupName"));
        QVERIFY(name != nullptr);
        QCOMPARE(name->text(), QStringLiteral("rclone backup"));
        AcceptMessageBox();
        ClickNext(wizard);
        QCOMPARE(wizard.result(), QDialog::Accepted);
    }
    QCOMPARE(cloud.Backups().size(), 2);
    const CloudBackup second_backup = cloud.Backups().back();
    QCOMPARE(QString::fromStdString(second_backup.name), QStringLiteral("rclone backup"));
    QCOMPARE(second_backup.provider.kind, ProviderKind::Rclone);
    QVERIFY(second_backup.auto_backup);
}

void CloudSetupWizardUiTest::configureCloudHasWizardButton() {
    ResetCloud();
    Core::System system;
    ConfigureCloud page{system};
    bool found = false;
    for (QPushButton* button : page.findChildren<QPushButton*>()) {
        if (button->text() == QStringLiteral("Set up cloud saves…")) {
            found = true;
        }
    }
    QVERIFY(found);
}

void CloudSetupWizardUiTest::sftpSharedProfile() {
    const char* url = std::getenv("EGLANTINE_TEST_SFTP_URL");
    const char* user = std::getenv("EGLANTINE_TEST_SFTP_USER");
    const char* key = std::getenv("EGLANTINE_TEST_SFTP_KEY");
    const char* remote = std::getenv("EGLANTINE_TEST_SFTP_PATH");
    if (url == nullptr || user == nullptr || key == nullptr || remote == nullptr) {
        QSKIP("live SFTP environment not set");
    }
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());
    QWidget host;

    ProviderConfig config{};
    config.kind = ProviderKind::Sftp;
    config.name = "Live server";
    config.url = url;
    config.port = 22;
    config.username = user;
    config.path = remote;
    config.auth = ProviderAuth::PublicKey;
    std::ifstream in{key, std::ios::binary};
    QVERIFY(in.good());
    config.private_key = std::string{std::istreambuf_iterator<char>{in},
                                     std::istreambuf_iterator<char>{}};

    CloudSetupWizard wizard{system, cloud, &host};
    wizard.show();
    QCoreApplication::processEvents();
    ClickNext(wizard);
    PrepareConnection(wizard, config);
    ClickNext(wizard);
    auto* profile_name =
        wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardProfileName"));
    QVERIFY(profile_name != nullptr);
    profile_name->setText(QStringLiteral("Live Wizard"));
    AcceptMessageBox();
    ClickNext(wizard);
    QCOMPARE(wizard.result(), QDialog::Accepted);
    QCOMPARE(cloud.Config().profiles.size(), 1);
    const CloudProfileLink link = cloud.Config().profiles.front();
    QCOMPARE(link.provider.kind, ProviderKind::Sftp);
    QCOMPARE(link.provider.url, std::string{url});
    QCOMPARE(link.provider.path, std::string{remote});
    QVERIFY(system.GetProfileManager().UserExists(Common::UUID{link.account_uuid}));
    const fs::path known_hosts =
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "known_hosts";
    QVERIFY(fs::exists(known_hosts));
    QVERIFY(fs::file_size(known_hosts) > 0);

    CloudSetupWizard second{system, cloud, &host};
    second.show();
    QCoreApplication::processEvents();
    ClickNext(second);
    PrepareConnection(second, config);
    auto* second_status = VisibleChild<QLabel>(second, "cloudWizardConnectionStatus");
    QVERIFY(second_status != nullptr);
    QVERIFY2(second_status->text().contains(QStringLiteral("Found shared profile")),
             qPrintable(second_status->text()));
}

void CloudSetupWizardUiTest::webdavSharedProfile() {
    const char* url = std::getenv("EGLANTINE_TEST_WEBDAV_URL");
    const char* user = std::getenv("EGLANTINE_TEST_WEBDAV_USER");
    const char* password = std::getenv("EGLANTINE_TEST_WEBDAV_PASSWORD");
    if (url == nullptr || user == nullptr || password == nullptr) {
        QSKIP("live WebDAV environment not set");
    }
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());
    QWidget host;

    ProviderConfig config{};
    config.kind = ProviderKind::Webdav;
    config.name = "Live WebDAV";
    config.url = url;
    config.username = user;
    config.password = password;
    config.auth = ProviderAuth::Password;

    CloudSetupWizard wizard{system, cloud, &host};
    wizard.show();
    QCoreApplication::processEvents();
    ClickNext(wizard);
    PrepareConnection(wizard, config);
    ClickNext(wizard);
    auto* name = wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardProfileName"));
    QVERIFY(name != nullptr);
    name->setText(QStringLiteral("WebDAV Wizard"));
    AcceptMessageBox();
    ClickNext(wizard);
    QCOMPARE(wizard.result(), QDialog::Accepted);
    QCOMPARE(cloud.Config().profiles.size(), 1);
    const CloudProfileLink link = cloud.Config().profiles.front();
    QCOMPARE(link.provider.kind, ProviderKind::Webdav);
    std::string normalized_url{url};
    while (!normalized_url.empty() && normalized_url.back() == '/') {
        normalized_url.pop_back();
    }
    QCOMPARE(link.provider.url, normalized_url);
    QVERIFY(system.GetProfileManager().UserExists(Common::UUID{link.account_uuid}));

    CloudSetupWizard second{system, cloud, &host};
    second.show();
    QCoreApplication::processEvents();
    ClickNext(second);
    PrepareConnection(second, config);
    auto* status = VisibleChild<QLabel>(second, "cloudWizardConnectionStatus");
    QVERIFY(status != nullptr);
    QVERIFY2(status->text().contains(QStringLiteral("Found shared profile")),
             qPrintable(status->text()));

    CloudSetupWizard backup{system, cloud, &host};
    backup.show();
    QCoreApplication::processEvents();
    auto* shared_check = backup.findChild<QCheckBox*>(QStringLiteral("cloudWizardSharedProfile"));
    QVERIFY(shared_check != nullptr);
    shared_check->setChecked(false);
    auto* backup_radio = backup.findChild<QCheckBox*>(QStringLiteral("cloudWizardBackup"));
    QVERIFY(backup_radio != nullptr);
    backup_radio->setChecked(true);
    ClickNext(backup);
    PrepareConnection(backup, config);
    ClickNext(backup);
    auto* backup_name = backup.findChild<QLineEdit*>(QStringLiteral("cloudWizardBackupName"));
    QVERIFY(backup_name != nullptr);
    QCOMPARE(backup_name->text(), QStringLiteral("Live WebDAV"));
    AcceptMessageBox();
    ClickNext(backup);
    QCOMPARE(backup.result(), QDialog::Accepted);
    QCOMPARE(cloud.Backups().size(), 1);
    QCOMPARE(cloud.Backups().front().provider.kind, ProviderKind::Webdav);
    QVERIFY(cloud.Backups().front().auto_backup);
}

void CloudSetupWizardUiTest::sharedAndBackupTogether() {
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());
    QWidget host;

    TempDir shared_folder;
    TempDir backup_folder;
    CloudSetupWizard wizard{system, cloud, &host};
    wizard.show();
    QCoreApplication::processEvents();

    auto* shared = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardSharedProfile"));
    auto* backup = wizard.findChild<QCheckBox*>(QStringLiteral("cloudWizardBackup"));
    auto* next = wizard.findChild<QPushButton*>(QStringLiteral("cloudWizardNext"));
    QVERIFY(shared != nullptr && backup != nullptr && next != nullptr);
    QVERIFY(shared->isChecked());
    QVERIFY(!backup->isChecked());
    QVERIFY(next->isEnabled());
    shared->setChecked(false);
    QVERIFY(!next->isEnabled());
    shared->setChecked(true);
    backup->setChecked(true);
    QVERIFY(next->isEnabled());

    ClickNext(wizard);
    PrepareConnection(wizard, FolderConfig(shared_folder.path));
    ClickNext(wizard);
    auto* profile_name = wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardProfileName"));
    QVERIFY(profile_name != nullptr);
    QCOMPARE(profile_name->text(), QString());
    profile_name->setText(QStringLiteral("Both Shared"));
    QVERIFY(next->isEnabled());
    QCOMPARE(next->text(), QStringLiteral("&Next"));
    ClickNext(wizard);

    PrepareConnection(wizard, FolderConfig(backup_folder.path));
    ClickNext(wizard);
    auto* backup_name = wizard.findChild<QLineEdit*>(QStringLiteral("cloudWizardBackupName"));
    QVERIFY(backup_name != nullptr);
    QCOMPARE(backup_name->text(), QStringLiteral("Cloud backup"));
    backup_name->setText(QStringLiteral("Both Backup"));
    QCOMPARE(next->text(), QStringLiteral("&Finish"));
    AcceptMessageBox();
    ClickNext(wizard);
    QCOMPARE(wizard.result(), QDialog::Accepted);
    QCOMPARE(cloud.Config().profiles.size(), 1);
    QCOMPARE(cloud.Backups().size(), 1);
    QCOMPARE(cloud.Config().profiles.front().provider.path, shared_folder.path.string());
    QCOMPARE(cloud.Backups().front().provider.path, backup_folder.path.string());
    QVERIFY(cloud.Backups().front().auto_backup);
    QVERIFY(system.GetProfileManager().UserExists(
        Common::UUID{cloud.Config().profiles.front().account_uuid}));
}

void CloudSetupWizardUiTest::webdavFieldsStaySeparated() {
    ResetNand();
    ResetCloud();
    Core::System system;
    Manager cloud{CloudConfigPath()};
    QVERIFY(cloud.Load());
    QWidget host;
    CloudSetupWizard wizard{system, cloud, &host};
    wizard.show();
    QCoreApplication::processEvents();
    ClickNext(wizard);
    auto* provider = VisibleChild<CloudProviderForm>(wizard);
    QVERIFY(provider != nullptr);
    ProviderConfig config{};
    config.kind = ProviderKind::Webdav;
    config.url = "https://cloud.example.com/remote.php/dav/files/me/eglantine/saves";
    config.username = "me";
    config.password = "pw";
    provider->SetConfig(config);
    QCoreApplication::processEvents();

    QList<QLineEdit*> edits;
    for (QLineEdit* edit : provider->findChildren<QLineEdit*>()) {
        if (edit->isVisible()) {
            edits.push_back(edit);
        }
    }
    auto* preset = provider->findChild<QComboBox*>(QStringLiteral("davPreset"));
    auto* server = provider->findChild<QLineEdit*>(QStringLiteral("davServer"));
    auto* folder = provider->findChild<QLineEdit*>(QStringLiteral("davFolder"));
    auto* custom_url = provider->findChild<QLineEdit*>(QStringLiteral("davUrl"));
    QVERIFY(preset != nullptr && server != nullptr && folder != nullptr && custom_url != nullptr);
    QCOMPARE(preset->currentText(), QStringLiteral("Nextcloud"));
    QCOMPARE(server->text(), QStringLiteral("https://cloud.example.com"));
    QCOMPARE(folder->text(), QStringLiteral("eglantine/saves"));
    QVERIFY(server->isVisible());
    QVERIFY(folder->isVisible());
    QVERIFY(!custom_url->isVisible());
    QCOMPARE(provider->Config().url, std::string(
                                         "https://cloud.example.com/remote.php/dav/files/me/"
                                         "eglantine/saves"));

    QCOMPARE(edits.size(), 5);
    int previous_bottom = -1;
    for (QLineEdit* edit : edits) {
        const QRect mapped(edit->mapTo(provider, QPoint(0, 0)), edit->size());
        QVERIFY2(mapped.height() >= edit->minimumSizeHint().height(),
                 qPrintable(QString::number(mapped.height())));
        QVERIFY2(mapped.top() >= previous_bottom,
                 qPrintable(QStringLiteral("%1 < %2").arg(mapped.top()).arg(previous_bottom)));
        previous_bottom = mapped.bottom() + 1;
    }

    server->setText(QStringLiteral("nextcloud.example.com"));
    folder->setText(QStringLiteral("My Saves/game saves"));
    const ProviderConfig built = provider->Config();
    QCOMPARE(built.url, std::string("https://nextcloud.example.com/remote.php/dav/files/me/"
                                    "My%20Saves/game%20saves"));
    QCOMPARE(built.name, std::string("Nextcloud"));
    QVERIFY(provider->IsReady());

    preset->setCurrentIndex(1);
    QCoreApplication::processEvents();
    QVERIFY(custom_url->isVisible());
    QVERIFY(!server->isVisible());
    QVERIFY(!folder->isVisible());
    custom_url->setText(QStringLiteral("https://dav.example.com/root"));
    const ProviderConfig custom = provider->Config();
    QCOMPARE(custom.url, std::string("https://dav.example.com/root"));
    QVERIFY(provider->IsReady());
}

int main(int argc, char** argv) {
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        return 1;
    }
    qputenv("XDG_CONFIG_HOME", (scratch.path() + QStringLiteral("/config")).toUtf8());
    qputenv("XDG_DATA_HOME", (scratch.path() + QStringLiteral("/data")).toUtf8());
    qputenv("XDG_CACHE_HOME", (scratch.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("HOME", scratch.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    std::error_code error;
    fs::current_path(scratch.path().toStdString(), error);
    Common::FS::CreateEdenPaths();
    QApplication app{argc, argv};
    QFile stylesheet(QStringLiteral(":/appearance/widgets.qss"));
    if (stylesheet.open(QFile::ReadOnly)) {
        QString rules = QString::fromUtf8(stylesheet.readAll());
        rules.replace(QStringLiteral("@check-ink@"), QStringLiteral("light"));
        rules.replace(QStringLiteral("@menu-bar-background@"), QStringLiteral("#202020"));
        rules.replace(QStringLiteral("@gpu-accurate-background@"), QStringLiteral("transparent"));
        rules.replace(QStringLiteral("@gpu-accurate-border@"), QStringLiteral("none"));
        rules.replace(QStringLiteral("@gpu-accurate-text@"), QStringLiteral("palette(button-text)"));
        rules.replace(QStringLiteral("@gpu-fast-background@"), QStringLiteral("transparent"));
        rules.replace(QStringLiteral("@gpu-fast-border@"), QStringLiteral("none"));
        rules.replace(QStringLiteral("@gpu-fast-text@"), QStringLiteral("palette(button-text)"));
        qApp->setStyleSheet(rules);
    }
    CloudSetupWizardUiTest test;
    return QTest::qExec(&test, argc, argv);
}
