// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/cloud_setup_wizard.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFont>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QStackedWidget>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/uuid.h"
#include "core/cloud/host.h"
#include "core/cloud/host_factory.h"
#include "core/cloud/manager.h"
#include "core/cloud/provider.h"
#include "core/core.h"
#include "core/hle/service/acc.h"
#include "yuzu/configuration/cloud_provider_form.h"
#include "yuzu/configuration/profile_images.h"

namespace {
namespace fs = std::filesystem;
using Core::Cloud::CloudBackup;
using Core::Cloud::CloudProfileLink;
using Core::Cloud::Entry;
using Core::Cloud::Error;
using Core::Cloud::OpenedHost;
using Core::Cloud::OpenHost;
using Core::Cloud::Profile;
using Core::Cloud::ProviderConfig;
using Core::Cloud::ProviderKind;
using Core::Cloud::Status;

struct BusyCursor {
    BusyCursor() {
        QApplication::setOverrideCursor(Qt::WaitCursor);
        QCoreApplication::processEvents();
    }
    ~BusyCursor() {
        QApplication::restoreOverrideCursor();
    }
    BusyCursor(const BusyCursor&) = delete;
    BusyCursor& operator=(const BusyCursor&) = delete;
};

QString StatusMessage(const Status& status, const std::string& fallback) {
    return QString::fromStdString(!status.message.empty() ? status.message : fallback);
}

QLabel* MakeHeading(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    QFont font = label->font();
    font.setBold(true);
    label->setFont(font);
    return label;
}

QLabel* MakeDescription(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setWordWrap(true);
    return label;
}

fs::path KnownHostsPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "known_hosts";
}

fs::path CloudDirectory() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud";
}
}

struct CloudSetupWizard::ModeFlow {
    Mode mode{Mode::SharedProfile};
    QWidget* connection_page{};
    CloudProviderForm* provider_form{};
    QLabel* provider_hint{};
    QPushButton* test_button{};
    QLabel* connection_status{};
    QWidget* details_page{};
    QLabel* shared_summary{};
    QLineEdit* profile_name{};
    QLineEdit* backup_name{};
    QCheckBox* auto_backup{};
    QLabel* details_status{};
    bool probed{};
    bool existing_profile{};
    std::string existing_profile_name;
};

CloudSetupWizard::CloudSetupWizard(Core::System& system_, Core::Cloud::Manager& cloud_,
                                   QWidget* parent)
    : QDialog(parent), system{system_}, cloud{cloud_},
      shared_flow_{std::make_unique<ModeFlow>()}, backup_flow_{std::make_unique<ModeFlow>()} {
    shared_flow_->mode = Mode::SharedProfile;
    backup_flow_->mode = Mode::Backup;

    setWindowTitle(tr("Set up cloud saves"));
    setModal(true);
    setMinimumWidth(580);

    pages_ = new QStackedWidget(this);
    pages_->addWidget(BuildPurposePage());
    auto* shared_connection = BuildConnectionPage(*shared_flow_, Mode::SharedProfile);
    shared_flow_->connection_page = shared_connection;
    pages_->addWidget(shared_connection);
    auto* shared_details = BuildSharedDetailsPage(*shared_flow_);
    shared_flow_->details_page = shared_details;
    pages_->addWidget(shared_details);
    auto* backup_connection = BuildConnectionPage(*backup_flow_, Mode::Backup);
    backup_flow_->connection_page = backup_connection;
    pages_->addWidget(backup_connection);
    auto* backup_details = BuildBackupDetailsPage(*backup_flow_);
    backup_flow_->details_page = backup_details;
    pages_->addWidget(backup_details);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    back_button_ = buttons->addButton(tr("&Back"), QDialogButtonBox::ActionRole);
    next_button_ = buttons->addButton(tr("&Next"), QDialogButtonBox::AcceptRole);
    back_button_->setObjectName(QStringLiteral("cloudWizardBack"));
    next_button_->setObjectName(QStringLiteral("cloudWizardNext"));
    next_button_->setDefault(true);
    connect(back_button_, &QPushButton::clicked, this, &CloudSetupWizard::OnBack);
    connect(next_button_, &QPushButton::clicked, this, &CloudSetupWizard::OnNext);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(pages_, 1);
    layout->addWidget(buttons);

    GoToPage(Page::Purpose);
}

CloudSetupWizard::~CloudSetupWizard() = default;

QWidget* CloudSetupWizard::BuildPurposePage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    layout->addWidget(MakeHeading(tr("What do you want to set up?"), page));
    layout->addWidget(MakeDescription(
        tr("Choose one or both. Each selection gets its own connection and folder next."), page));
    layout->addSpacing(12);

    shared_check_ = new QCheckBox(tr("Shared cloud profile"), page);
    shared_check_->setObjectName(QStringLiteral("cloudWizardSharedProfile"));
    shared_check_->setChecked(true);
    layout->addWidget(shared_check_);
    auto* shared_description = MakeDescription(
        tr("Play the same Switch profile and saves on more than one device. One person plays at a "
           "time, and saves follow the profile."),
        page);
    shared_description->setContentsMargins(24, 0, 0, 0);
    layout->addWidget(shared_description);
    layout->addSpacing(8);

    backup_check_ = new QCheckBox(tr("Personal cloud backups"), page);
    backup_check_->setObjectName(QStringLiteral("cloudWizardBackup"));
    layout->addWidget(backup_check_);
    auto* backup_description = MakeDescription(
        tr("Keep private copies of this device's saves in a cloud folder. Each game's saves are "
           "uploaded when it closes."),
        page);
    backup_description->setContentsMargins(24, 0, 0, 0);
    layout->addWidget(backup_description);
    layout->addStretch(1);

    connect(shared_check_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!checked) {
            ResetProbe(*shared_flow_);
        }
        UpdateButtons();
    });
    connect(backup_check_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!checked) {
            ResetProbe(*backup_flow_);
        }
        UpdateButtons();
    });
    return page;
}

QWidget* CloudSetupWizard::BuildConnectionPage(ModeFlow& flow, Mode mode) {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    layout->addWidget(MakeHeading(
        mode == Mode::SharedProfile ? tr("Where should the shared profile live?")
                                    : tr("Where should the backups live?"),
        page));
    layout->addWidget(MakeDescription(
        tr("Choose a provider and fill in its connection details. The connection is tested before "
           "you continue."),
        page));

    flow.provider_form = new CloudProviderForm(page);
    flow.provider_form->SetAllowedKinds(
        {ProviderKind::Folder, ProviderKind::Rclone, ProviderKind::Sftp, ProviderKind::Webdav});
    layout->addWidget(flow.provider_form);

    flow.provider_hint = MakeDescription(QString{}, page);
    layout->addWidget(flow.provider_hint);

    auto* test_row = new QHBoxLayout;
    flow.test_button = new QPushButton(tr("Test connection"), page);
    flow.test_button->setObjectName(QStringLiteral("cloudWizardTestConnection"));
    test_row->addWidget(flow.test_button);
    test_row->addStretch(1);
    layout->addLayout(test_row);

    flow.connection_status = MakeDescription(QString{}, page);
    flow.connection_status->setObjectName(QStringLiteral("cloudWizardConnectionStatus"));
    layout->addWidget(flow.connection_status);
    layout->addStretch(1);

    connect(flow.provider_form, &CloudProviderForm::Changed, this, [this, &flow] {
        ResetProbe(flow);
        flow.connection_status->clear();
        UpdateConnectionHint(flow);
        UpdateButtons();
        QTimer::singleShot(0, this, [this] { AdjustSize(); });
    });
    connect(flow.test_button, &QPushButton::clicked, this,
            [this, &flow] { OnTestConnection(flow); });
    UpdateConnectionHint(flow);
    return page;
}

QWidget* CloudSetupWizard::BuildSharedDetailsPage(ModeFlow& flow) {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    layout->addWidget(MakeHeading(tr("Shared profile"), page));
    flow.shared_summary = MakeDescription(QString{}, page);
    flow.shared_summary->setObjectName(QStringLiteral("cloudWizardSharedSummary"));
    layout->addWidget(flow.shared_summary);

    auto* form = new QFormLayout;
    flow.profile_name = new QLineEdit(page);
    flow.profile_name->setObjectName(QStringLiteral("cloudWizardProfileName"));
    flow.profile_name->setMaxLength(20);
    flow.profile_name->setPlaceholderText(tr("Profile name"));
    form->addRow(tr("Profile name"), flow.profile_name);
    layout->addLayout(form);

    layout->addWidget(MakeDescription(
        tr("The profile will appear in System → Profiles with a ⇄ marker. Other devices join it by "
           "setting up the same cloud location."),
        page));
    flow.details_status = MakeDescription(QString{}, page);
    flow.details_status->setObjectName(QStringLiteral("cloudWizardDetailsStatus"));
    layout->addWidget(flow.details_status);
    layout->addStretch(1);

    connect(flow.profile_name, &QLineEdit::textChanged, this, [this, &flow] {
        flow.details_status->clear();
        UpdateButtons();
    });
    return page;
}

QWidget* CloudSetupWizard::BuildBackupDetailsPage(ModeFlow& flow) {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    layout->addWidget(MakeHeading(tr("Backup location"), page));
    layout->addWidget(MakeDescription(
        tr("Give this backup location a name. It is listed under General → Cloud so you can edit "
           "or remove it later."),
        page));

    auto* form = new QFormLayout;
    flow.backup_name = new QLineEdit(page);
    flow.backup_name->setObjectName(QStringLiteral("cloudWizardBackupName"));
    flow.backup_name->setMaxLength(64);
    flow.backup_name->setPlaceholderText(tr("Cloud backup"));
    form->addRow(tr("Name"), flow.backup_name);
    layout->addLayout(form);

    flow.auto_backup = new QCheckBox(tr("Back up automatically when a game closes"), page);
    flow.auto_backup->setObjectName(QStringLiteral("cloudWizardAutoBackup"));
    flow.auto_backup->setChecked(true);
    layout->addWidget(flow.auto_backup);
    layout->addWidget(MakeDescription(
        tr("Only saves used by the Switch account selected when the game starts are backed up."),
        page));
    flow.details_status = MakeDescription(QString{}, page);
    flow.details_status->setObjectName(QStringLiteral("cloudWizardDetailsStatus"));
    layout->addWidget(flow.details_status);
    layout->addStretch(1);

    connect(flow.backup_name, &QLineEdit::textChanged, this, [this, &flow] {
        flow.details_status->clear();
        UpdateButtons();
    });
    return page;
}

void CloudSetupWizard::ResetProbe(ModeFlow& flow) {
    flow.probed = false;
    flow.existing_profile = false;
    flow.existing_profile_name.clear();
}

void CloudSetupWizard::BuildSteps() {
    steps_.clear();
    if (shared_check_->isChecked()) {
        steps_.push_back(Page::SharedConnection);
        steps_.push_back(Page::SharedDetails);
    }
    if (backup_check_->isChecked()) {
        steps_.push_back(Page::BackupConnection);
        steps_.push_back(Page::BackupDetails);
    }
}

void CloudSetupWizard::GoToPage(Page page) {
    page_ = page;
    pages_->setCurrentIndex(static_cast<int>(page));
    if (page == Page::SharedDetails) {
        shared_flow_->details_status->clear();
    } else if (page == Page::BackupDetails) {
        backup_flow_->details_status->clear();
    }
    UpdateButtons();
    AdjustSize();
}

void CloudSetupWizard::GoToStep(std::size_t index) {
    step_index_ = index;
    GoToPage(steps_[step_index_]);
}

void CloudSetupWizard::AdjustSize() {
    if (layout() != nullptr) {
        layout()->activate();
    }
    adjustSize();
}

bool CloudSetupWizard::ProfileNameValid(const ModeFlow& flow) const {
    const QString name = flow.profile_name->text().trimmed();
    return !name.isEmpty() && name.size() <= 20 && name.toUtf8().size() <= 32;
}

bool CloudSetupWizard::BackupNameValid(const ModeFlow& flow) const {
    return !flow.backup_name->text().trimmed().isEmpty();
}

void CloudSetupWizard::UpdateButtons() {
    if (page_ == Page::Purpose) {
        back_button_->setEnabled(false);
        const bool valid = shared_check_->isChecked() || backup_check_->isChecked();
        next_button_->setText(tr("&Next"));
        next_button_->setEnabled(valid);
        next_button_->setToolTip(valid ? QString{} : tr("Choose at least one thing to set up."));
        return;
    }

    back_button_->setEnabled(true);
    const bool details =
        page_ == Page::SharedDetails || page_ == Page::BackupDetails;
    const bool last = step_index_ + 1 >= steps_.size();
    next_button_->setText(details && last ? tr("&Finish") : tr("&Next"));
    if (!details) {
        next_button_->setEnabled(true);
        next_button_->setToolTip(QString{});
        return;
    }

    bool valid = true;
    QString tooltip;
    if (page_ == Page::SharedDetails) {
        valid = ProfileNameValid(*shared_flow_);
        tooltip = tr("Enter a profile name between 1 and 20 characters.");
    } else {
        valid = BackupNameValid(*backup_flow_);
        tooltip = tr("Enter a name for this backup location.");
    }
    next_button_->setEnabled(valid);
    next_button_->setToolTip(valid ? QString{} : tooltip);
}

void CloudSetupWizard::UpdateConnectionHint(ModeFlow& flow) {
    switch (flow.provider_form->Kind()) {
    case ProviderKind::Folder:
        flow.provider_hint->setText(tr(
            "Choose a folder on this device that is already synced by Dropbox, OneDrive or "
            "Syncthing, or a folder on a network share both devices can reach."));
        break;
    case ProviderKind::Rclone:
        flow.provider_hint->setText(tr(
            "Enter an rclone remote and folder, such as nextcloud:eglantine/saves. Install rclone "
            "and configure the remote first with rclone config."));
        break;
    case ProviderKind::Sftp:
        flow.provider_hint->setText(tr(
            "Connect to an SSH/SFTP server with a password or key. Leave the folder empty for the "
            "login's home folder."));
        break;
    case ProviderKind::Webdav:
        flow.provider_hint->setText(tr(
            "Use the Nextcloud preset and enter your server, existing folder, username and app "
            "password, or choose Custom WebDAV and enter the full URL including the folder."));
        break;
    default:
        flow.provider_hint->clear();
        break;
    }
}

void CloudSetupWizard::PopulateDetails(ModeFlow& flow) {
    if (flow.mode == Mode::SharedProfile) {
        if (flow.existing_profile) {
            flow.shared_summary->setText(
                tr("This location already holds the shared profile \"%1\". Press Finish to join it "
                   "on this device.")
                    .arg(QString::fromStdString(flow.existing_profile_name)));
            flow.profile_name->setReadOnly(true);
            flow.profile_name->setText(QString::fromStdString(flow.existing_profile_name));
        } else {
            flow.shared_summary->setText(
                tr("This location is empty. Pick a name and press Finish to create the shared "
                   "profile."));
            flow.profile_name->setReadOnly(false);
            flow.profile_name->clear();
        }
    } else {
        const ProviderConfig config = flow.provider_form->Config();
        const QString provider_name = QString::fromStdString(config.name);
        const QString display_name =
            QString::fromUtf8(Core::Cloud::ProviderDisplayName(config.kind));
        if (provider_name.isEmpty() || provider_name == display_name) {
            flow.backup_name->setText(config.kind == ProviderKind::Folder
                                          ? tr("Cloud backup")
                                          : tr("%1 backup").arg(display_name));
        } else {
            flow.backup_name->setText(provider_name);
        }
    }
    flow.details_status->clear();
    UpdateButtons();
}

bool CloudSetupWizard::ProbeConnection(ModeFlow& flow) {
    flow.connection_status->clear();
    QString reason;
    if (!flow.provider_form->IsReady(&reason)) {
        flow.connection_status->setText(reason);
        ResetProbe(flow);
        return false;
    }

    const ProviderConfig config = flow.provider_form->Config();
    const BusyCursor busy;
    flow.connection_status->setText(tr("Testing connection…"));
    QCoreApplication::processEvents();

    const auto fail = [this, &flow](const QString& message) {
        flow.connection_status->setText(message);
        ResetProbe(flow);
        return false;
    };

    const auto connected_message = [](const Status& status, const std::string& error) {
        return !status.message.empty() ? QString::fromStdString(status.message)
                                       : QString::fromStdString(error);
    };

    std::error_code ec;
    fs::create_directories(CloudDirectory(), ec);
    std::string error;
    OpenedHost opened;
    const Status connected = OpenHost(config, KnownHostsPath(), opened, error);
    if (!connected) {
        return fail(tr("Connection failed: %1").arg(connected_message(connected, error)));
    }

    if (flow.mode == Mode::SharedProfile) {
        Profile profile;
        const Status read = cloud.ReadProfileAt(*opened.host, opened.base, profile);
        if (read) {
            const Common::UUID account{profile.account_uuid};
            if (!profile.shared || account.IsInvalid()) {
                return fail(tr("That location does not hold a usable shared cloud profile."));
            }
            flow.existing_profile = true;
            flow.existing_profile_name = profile.name;
            flow.probed = true;
            flow.connection_status->setText(
                tr("Connected. Found shared profile \"%1\".")
                    .arg(QString::fromStdString(profile.name)));
            return true;
        }
        if (read.error != Error::NotFound) {
            return fail(tr("Cannot read the shared profile: %1").arg(StatusMessage(read, {})));
        }
        if ((config.kind == ProviderKind::Sftp && !opened.base.empty()) ||
            config.kind == ProviderKind::Webdav) {
            std::vector<Entry> entries;
            const Status listed = opened.host->List("", entries);
            if (!listed) {
                return fail(tr("The cloud folder does not exist or cannot be reached: %1")
                                .arg(StatusMessage(listed, {})));
            }
        }
        flow.existing_profile = false;
        flow.existing_profile_name.clear();
        flow.probed = true;
        flow.connection_status->setText(
            tr("Connected. A new shared profile will be created in this location."));
        return true;
    }

    if (config.kind == ProviderKind::Rclone) {
        std::vector<Entry> entries;
        const Status listed = opened.host->List("", entries);
        if (!listed && listed.error != Error::NotFound) {
            return fail(
                tr("Connection failed: %1").arg(StatusMessage(listed, "cannot reach the remote")));
        }
        flow.probed = true;
        flow.connection_status->setText(
            !listed ? tr("Connected. The folder will be created on the first upload.")
                    : tr("Connected."));
        return true;
    }

    if (config.kind == ProviderKind::Sftp && opened.base.empty()) {
        flow.probed = true;
        flow.connection_status->setText(tr("Connected."));
        return true;
    }

    std::vector<Entry> entries;
    const Status listed = opened.host->List("", entries);
    if (!listed) {
        return fail(tr("Connection failed: %1").arg(StatusMessage(listed, "folder not found")));
    }
    flow.probed = true;
    flow.connection_status->setText(tr("Connected."));
    return true;
}

void CloudSetupWizard::OnTestConnection(ModeFlow& flow) {
    ProbeConnection(flow);
}

void CloudSetupWizard::OnNext() {
    switch (page_) {
    case Page::Purpose:
        BuildSteps();
        if (steps_.empty()) {
            return;
        }
        GoToStep(0);
        break;
    case Page::SharedConnection:
        if (!shared_flow_->probed && !ProbeConnection(*shared_flow_)) {
            return;
        }
        PopulateDetails(*shared_flow_);
        GoToStep(step_index_ + 1);
        if (!shared_flow_->profile_name->isReadOnly()) {
            shared_flow_->profile_name->setFocus();
        }
        break;
    case Page::SharedDetails:
        if (!ProfileNameValid(*shared_flow_)) {
            return;
        }
        if (step_index_ + 1 < steps_.size()) {
            GoToStep(step_index_ + 1);
        } else {
            FinishWizard();
        }
        break;
    case Page::BackupConnection:
        if (!backup_flow_->probed && !ProbeConnection(*backup_flow_)) {
            return;
        }
        PopulateDetails(*backup_flow_);
        GoToStep(step_index_ + 1);
        backup_flow_->backup_name->setFocus();
        break;
    case Page::BackupDetails:
        if (!BackupNameValid(*backup_flow_)) {
            return;
        }
        if (step_index_ + 1 < steps_.size()) {
            GoToStep(step_index_ + 1);
        } else {
            FinishWizard();
        }
        break;
    }
}

void CloudSetupWizard::OnBack() {
    if (page_ == Page::Purpose) {
        return;
    }
    if (step_index_ == 0) {
        GoToPage(Page::Purpose);
    } else {
        GoToStep(step_index_ - 1);
    }
}

void CloudSetupWizard::FinishWizard() {
    QStringList summaries;
    if (shared_check_->isChecked()) {
        QString summary;
        if (!ApplySharedProfile(*shared_flow_, summary)) {
            return;
        }
        summaries.push_back(summary);
    }
    if (backup_check_->isChecked()) {
        QString summary;
        if (!ApplyBackup(*backup_flow_, summary)) {
            return;
        }
        summaries.push_back(summary);
    }
    if (summaries.isEmpty()) {
        return;
    }
    QMessageBox::information(this, tr("Cloud saves"), summaries.join(QStringLiteral("\n\n")));
    accept();
}

bool CloudSetupWizard::ApplySharedProfile(ModeFlow& flow, QString& summary) {
    if (!ProfileNameValid(flow)) {
        return false;
    }
    const ProviderConfig config = flow.provider_form->Config();
    const QString requested_name = flow.profile_name->text().trimmed();

    const BusyCursor busy;
    const auto fail = [this, &flow](const QString& message) {
        flow.details_status->setText(message);
        QMessageBox::warning(this, tr("Shared cloud profile"), message);
        return false;
    };

    std::error_code ec;
    fs::create_directories(CloudDirectory(), ec);
    std::string error;
    OpenedHost opened;
    const Status connected = OpenHost(config, KnownHostsPath(), opened, error);
    if (!connected) {
        return fail(tr("Connection failed: %1").arg(StatusMessage(connected, error)));
    }

    Profile profile;
    const Status read = cloud.ReadProfileAt(*opened.host, opened.base, profile);
    bool create = false;
    std::string name = requested_name.toStdString();
    if (read) {
        const Common::UUID account{profile.account_uuid};
        if (!profile.shared || account.IsInvalid()) {
            return fail(tr("That location does not hold a usable shared cloud profile."));
        }
        create = false;
        name = profile.name;
    } else if (read.error == Error::NotFound) {
        if ((config.kind == ProviderKind::Sftp && !opened.base.empty()) ||
            config.kind == ProviderKind::Webdav) {
            std::vector<Entry> entries;
            if (!opened.host->List("", entries)) {
                return fail(tr("The cloud folder does not exist or cannot be reached."));
            }
        }
        create = true;
    } else {
        return fail(tr("Cannot read the shared profile: %1").arg(StatusMessage(read, {})));
    }

    CloudProfileLink link;
    const Status added =
        cloud.AddProfile(*opened.host, opened.base, create, name, link, {}, config);
    if (!added) {
        return fail(StatusMessage(added, "cannot save the shared profile"));
    }

    const Common::UUID account{link.account_uuid};
    if (account.IsInvalid()) {
        return fail(tr("The profile has no usable account ID."));
    }

    auto& profiles = system.GetProfileManager();
    if (!profiles.UserExists(account)) {
        const auto created = profiles.CreateNewUser(account, link.name);
        if (created.IsError()) {
            return fail(tr("The account could not be created. The account service returned error %1.")
                            .arg(created.raw));
        }
        profiles.WriteUserSaveFile();
        profiles.ResetUserSaveFile();
        if (!profiles.UserExists(account)) {
            return fail(tr("The account was created but could not be written to disk. Check that "
                           "the NAND folder is writable, then try again."));
        }
    }

    std::vector<u8> avatar;
    if (opened.host->Download("avatar.jpg", avatar)) {
        const QImage image = QImage::fromData(avatar.data(), static_cast<int>(avatar.size()));
        if (!image.isNull()) {
            const QPixmap picture = QPixmap::fromImage(image).scaled(
                256, 256, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
            QString image_error;
            if (!ProfileImages::Save(account, picture, &image_error)) {
                LOG_WARNING(Frontend, "cloud: cannot save the shared profile picture: {}",
                            image_error.toStdString());
            }
        }
    }

    summary = tr("Shared profile \"%1\" is ready. It appears in System → Profiles with a ⇄ marker.")
                  .arg(QString::fromStdString(link.name));
    return true;
}

bool CloudSetupWizard::ApplyBackup(ModeFlow& flow, QString& summary) {
    const QString name = flow.backup_name->text().trimmed();
    if (name.isEmpty()) {
        return false;
    }
    const ProviderConfig config = flow.provider_form->Config();
    CloudBackup backup;
    const Status added = cloud.AddBackup(config, name.toStdString(), backup);
    if (!added) {
        const QString message = StatusMessage(added, "cannot add the backup location");
        flow.details_status->setText(message);
        QMessageBox::warning(this, tr("Cloud backups"), message);
        return false;
    }
    if (flow.auto_backup->isChecked()) {
        const Status updated = cloud.UpdateBackup(backup.id, config, true);
        if (!updated) {
            const QString message = StatusMessage(updated, "cannot enable automatic backups");
            flow.details_status->setText(message);
            QMessageBox::warning(this, tr("Cloud backups"), message);
            return false;
        }
    }
    summary = tr("Backup location \"%1\" is ready.").arg(name);
    return true;
}
