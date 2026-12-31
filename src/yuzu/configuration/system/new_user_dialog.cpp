// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include "common/common_types.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/uuid.h"
#include "yuzu/configuration/system/profile_avatar_dialog.h"
#include "core/cloud/avatar.h"
#include "core/cloud/host_factory.h"
#include "core/cloud/manager.h"
#include "core/constants.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/romfs.h"
#include "core/hle/service/acc.h"
#include "core/hle/service/filesystem_types.h"
#include "qt_common/qt_common.h"
#include "yuzu/configuration/cloud_provider_form.h"
#include "yuzu/configuration/system/new_user_dialog.h"
#include "yuzu/util/image_store_provider.h"
#include "yuzu/util/qml_message_box.h"

#include <QBuffer>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QImage>
#include <QPushButton>
#include <QQmlEngine>
#include <QQuickWidget>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <fmt/format.h>

namespace fs = std::filesystem;

QPixmap NewUserDialog::DefaultAvatar() {
    QPixmap icon;

    icon.fill(Qt::black);
    icon.loadFromData(Core::Constants::ACCOUNT_BACKUP_JPEG.data(),
                      static_cast<u32>(Core::Constants::ACCOUNT_BACKUP_JPEG.size()));

    return icon.scaled(64, 64, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

QString NewUserDialog::GetImagePath(const Common::UUID& uuid) {
    const auto path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

QPixmap NewUserDialog::GetIcon(const Common::UUID& uuid) {
    QPixmap icon{GetImagePath(uuid)};

    if (!icon) {
        return DefaultAvatar();
    }

    return icon;
}

NewUserDialog::NewUserDialog(Common::UUID uuid, const std::string& username, const QString& title,
                             QWidget* parent)
    : QmlDialog(parent), images{new ImageStoreProvider} {
    m_editing = true;
    setup(uuid, username, title);
}

NewUserDialog::NewUserDialog(QWidget* parent) : QmlDialog(parent), images{new ImageStoreProvider} {
    setup(Common::UUID::MakeRandom(), "Eglantine", tr("New User"));
}

NewUserDialog::NewUserDialog(Core::Cloud::Manager& cloud_, QWidget* parent)
    : QmlDialog(parent), images{new ImageStoreProvider}, cloud{&cloud_} {
    setup(Common::UUID::MakeRandom(), "Eglantine", tr("New User"));
}

void NewUserDialog::setup(Common::UUID uuid, const std::string& username, const QString& title) {
    setObjectName(QStringLiteral("newUserDialog"));
    setWindowTitle(title);
    View()->engine()->addImageProvider(QStringLiteral("newuser"), images);

    if (!m_editing) {
        uuid_text = QString::fromStdString(uuid.RawString()).toUpper();
    } else {
        QByteArray bytes = QByteArray::fromHex(QString::fromStdString(uuid.RawString()).toLatin1());
        std::reverse(bytes.begin(), bytes.end());
        uuid_text = QString::fromLatin1(bytes.toHex().toUpper());
    }
    username_text = QString::fromStdString(username);
    uuid_hint_ = tr("UUID must be 32 hex characters (0-9, A-F)");

    setImage(GetIcon(uuid));

    connect(this, &QDialog::accepted, this, &NewUserDialog::dispatchUser);

    avatar_dialog = new ProfileAvatarDialog(this);

    if (cloud != nullptr) {
        provider = new CloudProviderForm(this);
        provider->hide();
        QString reason;
        const bool provider_ready = provider->IsReady(&reason);
        cloud_status_ = provider_ready ? QString{} : reason;
        connect(provider, &CloudProviderForm::Changed, this, [this] {
            if (cloud_mode_) {
                UpdateCloudState();
            } else {
                emit cloudChanged();
            }
        });
    }

    Expose(QStringLiteral("newUser"), this);
    LoadQml(QUrl{QStringLiteral("qrc:/qml/NewUser.qml")});
}

NewUserDialog::~NewUserDialog() = default;

bool NewUserDialog::isDefaultAvatar() const {
    return m_isDefaultAvatar;
}

void NewUserDialog::setIsDefaultAvatar(bool newIsDefaultAvatar) {
    if (m_isDefaultAvatar == newIsDefaultAvatar)
        return;
    m_isDefaultAvatar = newIsDefaultAvatar;
    emit isDefaultAvatarChanged(m_isDefaultAvatar);
}

void NewUserDialog::selectImage() {
    const auto file = QFileDialog::getOpenFileName(this, tr("Select User Image"), QString(),
                                                   tr("Image Formats (*.jpg *.jpeg *.png *.bmp)"));
    if (file.isEmpty()) {
        return;
    }

    QPixmap image(file);
    if (image.isNull()) {
        return;
    }
    if (image.width() != 256 || image.height() != 256) {
        image = image.scaled(256, 256, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    }

    setImage(image);
    setIsDefaultAvatar(false);
}

void NewUserDialog::setAvatar() {
    if (!avatar_dialog->AreImagesLoaded()) {
        if (!LoadAvatarData()) {
            return;
        }
    }
    if (avatar_dialog->exec() == QDialog::Accepted) {
        const QPixmap selected = avatar_dialog->GetSelectedAvatar();
        if (!selected.isNull()) {
            setImage(selected);
            setIsDefaultAvatar(false);
        }
    }
}

bool NewUserDialog::LoadAvatarData() {
    constexpr u64 AvatarImageDataId = 0x010000000000080AULL;

    auto* bis_system = QtCommon::system->GetFileSystemController().GetSystemNANDContents();
    if (!bis_system) {
        QmlMessageBox::Warning(this, tr("No firmware available"),
                               tr("Please install the firmware to use firmware avatars."));
        return false;
    }
    const auto nca = bis_system->GetEntry(AvatarImageDataId, FileSys::ContentRecordType::Data);
    if (!nca) {
        QmlMessageBox::Warning(this, tr("Error loading archive"),
                               tr("Archive is not available. Please install/reinstall firmware."));
        return false;
    }
    const auto romfs = nca->GetRomFS();
    if (!romfs) {
        QmlMessageBox::Warning(
            this, tr("Error loading archive"),
            tr("Could not locate RomFS. Your file or decryption keys may be corrupted."));
        return false;
    }
    const auto extracted = FileSys::ExtractRomFS(romfs);
    if (!extracted) {
        QmlMessageBox::Warning(
            this, tr("Error extracting archive"),
            tr("Could not extract RomFS. Your file or decryption keys may be corrupted."));
        return false;
    }
    const auto chara_dir = extracted->GetSubdirectory("chara");
    if (!chara_dir) {
        QmlMessageBox::Warning(this, tr("Error finding image directory"),
                               tr("Failed to find image directory in the archive."));
        return false;
    }

    QVector<QPixmap> avatars;
    for (const auto& item : chara_dir->GetFiles()) {
        if (item->GetExtension() != "szs") {
            continue;
        }

        auto image_data = DecompressYaz0(item);
        if (image_data.empty()) {
            continue;
        }
        QImage image(reinterpret_cast<const uchar*>(image_data.data()), 256, 256,
                     QImage::Format_RGBA8888);
        avatars.append(QPixmap::fromImage(image));
    }

    if (avatars.isEmpty()) {
        QmlMessageBox::Warning(this, tr("No avatars found"),
                               tr("No avatar avatars were found in the archive."));
        return false;
    }

    avatar_dialog->LoadImages(avatars);
    return true;
}

std::vector<uint8_t> NewUserDialog::DecompressYaz0(const FileSys::VirtualFile& file) {
    if (!file) {
        throw std::invalid_argument("Null file pointer passed to DecompressYaz0");
    }

    uint32_t magic{};
    file->ReadObject(&magic, 0);
    if (magic != Common::MakeMagic('Y', 'a', 'z', '0')) {
        return std::vector<uint8_t>();
    }

    uint32_t decoded_length{};
    file->ReadObject(&decoded_length, 4);
    decoded_length = Common::swap32(decoded_length);

    std::size_t input_size = file->GetSize() - 16;
    std::vector<uint8_t> input(input_size);
    file->ReadBytes(input.data(), input_size, 16);

    uint32_t input_offset{};
    uint32_t output_offset{};
    std::vector<uint8_t> output(decoded_length);

    uint16_t mask{};
    uint8_t header{};

    while (output_offset < decoded_length) {
        if ((mask >>= 1) == 0) {
            header = input[input_offset++];
            mask = 0x80;
        }

        if ((header & mask) != 0) {
            if (output_offset == output.size()) {
                break;
            }
            output[output_offset++] = input[input_offset++];
        } else {
            uint8_t byte1 = input[input_offset++];
            uint8_t byte2 = input[input_offset++];

            uint32_t dist = ((byte1 & 0xF) << 8) | byte2;
            uint32_t position = output_offset - (dist + 1);

            uint32_t length = byte1 >> 4;
            if (length == 0) {
                length = static_cast<uint32_t>(input[input_offset++]) + 0x12;
            } else {
                length += 2;
            }

            uint32_t gap = output_offset - position;
            uint32_t non_overlapping_length = length;

            if (non_overlapping_length > gap) {
                non_overlapping_length = gap;
            }

            std::memcpy(&output[output_offset], &output[position], non_overlapping_length);
            output_offset += non_overlapping_length;
            position += non_overlapping_length;
            length -= non_overlapping_length;

            while (length-- > 0) {
                output[output_offset++] = output[position++];
            }
        }
    }

    return output;
}

void NewUserDialog::setImage(const QPixmap& pixmap) {
    m_pixmap = pixmap;
    images->Set(QStringLiteral("avatar"), m_pixmap.toImage());
    ++image_revision;
    emit imageChanged();
}

QString NewUserDialog::imageSource() const {
    return QStringLiteral("image://newuser/avatar?r=%1").arg(image_revision);
}

void NewUserDialog::revertImage() {
    setImage(DefaultAvatar());
    setIsDefaultAvatar(true);
}

void NewUserDialog::generateUUID() {
    if (m_editing) {
        return;
    }
    Common::UUID uuid = Common::UUID::MakeRandom();
    setUuid(QString::fromStdString(uuid.RawString()).toUpper());
}

void NewUserDialog::setUuid(const QString& text) {
    if (m_editing || uuid_text == text) {
        return;
    }
    uuid_text = text;
    emit userChanged();
}

void NewUserDialog::setUsername(const QString& text) {
    if (username_text == text) {
        return;
    }
    username_text = text;
    emit userChanged();
    if (!updating_cloud_ && IsCloudMode()) {
        UpdateCloudState();
    }
}

bool NewUserDialog::uuidValid() const {
    static const QRegularExpression pattern{
        QRegularExpression::anchoredPattern(QStringLiteral("[0-9a-fA-F]{32}"))};
    return pattern.match(uuid_text).hasMatch();
}

bool NewUserDialog::UsernameShapeValid() const {
    static const QRegularExpression pattern{
        QRegularExpression::anchoredPattern(QStringLiteral(".{1,20}"))};
    return pattern.match(username_text).hasMatch();
}

bool NewUserDialog::usernameValid() const {
    return UsernameShapeValid() && static_cast<std::size_t>(username_text.toUtf8().size()) <=
                                       Service::Account::profile_username_size;
}

bool NewUserDialog::canAccept() const {
    if (IsCloudMode()) {
        return cloud_ready_ && usernameValid();
    }
    return uuidValid() && usernameValid();
}

QString NewUserDialog::uuidToolTip() const {
    return uuidValid() ? tr("All Good", "Tooltip")
                       : tr("Must be 32 hex characters (0-9, a-f)", "Tooltip");
}

QString NewUserDialog::usernameToolTip() const {
    if (usernameValid()) {
        return tr("All Good", "Tooltip");
    }
    return UsernameShapeValid()
               ? tr("Too long: the profile field holds 32 bytes, use fewer or shorter characters",
                    "Tooltip")
               : tr("Must be between 1 and 20 characters", "Tooltip");
}

void NewUserDialog::dispatchUser() {
    if (forced_uuid) {
        User user{};
        user.username = forced_name;
        user.uuid = *forced_uuid;
        user.pixmap = m_pixmap;
        emit userAdded(user);
        return;
    }
    if (!uuidValid() || !usernameValid()) {
        return;
    }
    QByteArray bytes = QByteArray::fromHex(uuid_text.toLatin1());

    std::array<u8, 16> uuid_arr;
    std::copy_n(reinterpret_cast<const u8*>(bytes.constData()), 16, uuid_arr.begin());

    if (!m_editing) {
        std::ranges::reverse(uuid_arr);
    }

    Common::UUID uuid(uuid_arr);

    User user{
        .username = username_text,
        .uuid = uuid,
        .pixmap = m_pixmap,
    };

    emit userAdded(user);
}

namespace {

QString ReversedUuidText(std::string_view raw) {
    QByteArray bytes = QByteArray::fromHex(QByteArray::fromStdString(std::string{raw}).toLower());
    std::reverse(bytes.begin(), bytes.end());
    return QString::fromLatin1(bytes.toHex().toUpper());
}

}

bool NewUserDialog::IsCloudMode() const {
    return !m_editing && cloud != nullptr && cloud_mode_;
}

void NewUserDialog::setCloudMode(bool enabled) {
    if (m_editing || cloud == nullptr || cloud_mode_ == enabled) {
        return;
    }
    cloud_mode_ = enabled;
    UpdateCloudState();
    QTimer::singleShot(0, this, [this] { FitToContents(); });
}

QString NewUserDialog::cloudLocation() const {
    if (provider == nullptr) {
        return {};
    }
    const Core::Cloud::ProviderConfig config = provider->Config();
    QString where = QString::fromStdString(config.path.empty() ? config.url : config.path);
    QString text = QString::fromUtf8(Core::Cloud::ProviderDisplayName(config.kind));
    if (!where.isEmpty()) {
        text += QStringLiteral(": ") + where;
    }
    return text;
}

void NewUserDialog::UpdateCloudState() {
    if (m_editing || cloud == nullptr || provider == nullptr) {
        return;
    }

    updating_cloud_ = true;

    auto finish = [this] {
        updating_cloud_ = false;
        emit cloudChanged();
        emit userChanged();
    };

    if (!IsCloudMode()) {
        if (cloud_state_active_) {
            cloud_state_active_ = false;
            forced_uuid.reset();
            pending_account_uuid.reset();
            username_locked_ = false;
            image_controls_enabled_ = true;
            cloud_status_.clear();
            cloud_ready_ = true;
            uuid_hint_ = tr("UUID must be 32 hex characters (0-9, A-F)");
            generateUUID();
        } else {
            image_controls_enabled_ = true;
            username_locked_ = false;
            cloud_ready_ = true;
        }
        finish();
        return;
    }

    cloud_state_active_ = true;

    QString reason;
    const QString folder = provider->FolderPath();
    if (!provider->IsReady(&reason)) {
        pending_account_uuid.reset();
        forced_uuid.reset();
        cloud_ready_ = false;
        username_locked_ = false;
        SetImageControlsEnabled(true);
        setUuid(QString{});
        uuid_hint_ = tr("Shared profile: the ID belongs to the profile, not to this device.");
        cloud_status_ = reason;
        finish();
        return;
    }

    if (!provider->IsLocalFolder()) {
        forced_uuid.reset();
        uuid_hint_ = tr("Shared profile: this ID belongs to the profile in the provider.");
        username_locked_ = false;
        SetImageControlsEnabled(true);

        if (!pending_account_uuid) {
            pending_account_uuid = Core::Cloud::NewId();
        }
        setUuid(ReversedUuidText(*pending_account_uuid));

        const QString name = username_text.trimmed();
        cloud_ready_ = !name.isEmpty() && name.toUtf8().size() <= 32;
        if (!Core::Cloud::ProviderIsAvailable(provider->Kind())) {
            cloud_status_ = tr("%1 is not wired to the sync engine yet. Pressing OK keeps the "
                               "connection details, but the profile cannot sync.")
                                .arg(QString::fromUtf8(
                                    Core::Cloud::ProviderDisplayName(provider->Kind())));
        } else {
            cloud_status_ = tr("OK connects to %1 and creates the profile there, or joins it if "
                               "the folder already holds one.")
                                .arg(QString::fromStdString(provider->Config().url));
        }
        finish();
        return;
    }

    const fs::path root = Core::Cloud::PathFromUtf8(folder.toStdString());
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        cloud_status_ = tr("That folder does not exist.");
        username_locked_ = false;
        cloud_ready_ = false;
        finish();
        return;
    }

    Core::Cloud::Profile profile{};
    const Core::Cloud::Status status = cloud->ReadProfileAt(root, profile);

    if (status) {
        username_text = QString::fromStdString(profile.name);
        username_locked_ = true;
        setUuid(ReversedUuidText(profile.account_uuid));
        uuid_hint_ =
            tr("Shared profile: the ID comes from the folder so every device uses the same saves.");
        cloud_status_ = tr("This folder already holds the shared profile \"%1\". You will join it.")
                            .arg(QString::fromStdString(profile.name));

        if (const auto avatar = Core::Cloud::LoadProfileAvatar(root); avatar) {
            const QImage image = QImage::fromData(avatar->data(), static_cast<int>(avatar->size()));
            if (!image.isNull()) {
                setImage(QPixmap::fromImage(image).scaled(64, 64, Qt::IgnoreAspectRatio,
                                                          Qt::SmoothTransformation));
            }
        }
        pending_account_uuid.reset();
        cloud_ready_ = true;
        SetImageControlsEnabled(false);
    } else if (status.error == Core::Cloud::Error::NotFound) {
        SetImageControlsEnabled(true);
        username_locked_ = false;
        if (!pending_account_uuid) {
            pending_account_uuid = Core::Cloud::NewId();
        }
        setUuid(ReversedUuidText(*pending_account_uuid));
        uuid_hint_ = tr("Shared profile: this ID will be stored in the folder for every device to use.");
        cloud_status_ =
            tr("A new shared profile will be created in this folder. Friends join it by picking "
               "the same folder.");
        const QString name = username_text.trimmed();
        cloud_ready_ = !name.isEmpty() && name.toUtf8().size() <= 32;
    } else {
        cloud_status_ = QString::fromStdString(status.message);
        cloud_ready_ = false;
        username_locked_ = false;
        SetImageControlsEnabled(true);
    }

    finish();
}

void NewUserDialog::SetImageControlsEnabled(bool enabled) {
    image_controls_enabled_ = enabled;
}

void NewUserDialog::configureCloudLocation() {
    if (cloud == nullptr || provider == nullptr) {
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Cloud location"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new CloudProviderForm(&dialog);
    form->SetConfig(provider->Config());
    layout->addWidget(form);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    auto refresh = [form, ok] {
        QString reason;
        ok->setEnabled(form->IsReady(&reason));
    };
    connect(form, &CloudProviderForm::Changed, &dialog, refresh);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    refresh();

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    provider->SetConfig(form->Config());
    UpdateCloudState();
    QTimer::singleShot(0, this, [this] { FitToContents(); });
}

bool NewUserDialog::ApplyRemoteProfile(const Core::Cloud::ProviderConfig& config) {
    std::error_code ec;
    const fs::path known_hosts =
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cloud" / "known_hosts";
    fs::create_directories(known_hosts.parent_path(), ec);

    std::string error;
    Core::Cloud::OpenedHost opened;
    const Core::Cloud::Status connected =
        Core::Cloud::OpenHost(config, known_hosts, opened, error);
    if (!connected) {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               tr("Cannot connect to %1.\n\n%2")
                                   .arg(QString::fromStdString(config.url))
                                   .arg(QString::fromStdString(connected.message)));
        return false;
    }

    Core::Cloud::Profile profile{};
    const Core::Cloud::Status read = cloud->ReadProfileAt(*opened.host, opened.base, profile);

    bool create = false;
    std::string name;
    if (read) {
        if (!QmlMessageBox::Question(
                this, tr("Join shared profile"),
                tr("This place already holds the shared profile \"%1\". Join it?")
                    .arg(QString::fromStdString(profile.name)))) {
            return false;
        }
        name = profile.name;
    } else if (read.error == Core::Cloud::Error::NotFound) {
        create = true;
        name = username_text.trimmed().toStdString();
        if (name.empty()) {
            QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                                   tr("Give the profile a name first."));
            return false;
        }
    } else {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               QString::fromStdString(read.message));
        return false;
    }

    Core::Cloud::CloudProfileLink link{};
    const Core::Cloud::Status added = cloud->AddProfile(
        *opened.host, opened.base, create, name, link,
        pending_account_uuid ? *pending_account_uuid : std::string{}, config);
    if (!added) {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               QString::fromStdString(added.message));
        return false;
    }

    if (create && !isDefaultAvatar()) {
        QByteArray encoded;
        QBuffer buffer{&encoded};
        buffer.open(QIODevice::WriteOnly);
        if (m_pixmap.save(&buffer, "JPEG", 100)) {
            const auto* bytes = reinterpret_cast<const u8*>(encoded.constData());
            const std::span<const u8> avatar_bytes{bytes, static_cast<size_t>(encoded.size())};
            if (const Core::Cloud::Status uploaded =
                    opened.host->Upload(Core::Cloud::JoinPath(opened.base, "avatar.jpg"),
                                        avatar_bytes);
                !uploaded) {
                LOG_WARNING(Frontend, "cloud: cannot upload the profile picture: {}",
                            uploaded.message);
            }
        }
    } else if (!create) {
        std::vector<u8> picture;
        if (opened.host->Download(Core::Cloud::JoinPath(opened.base, "avatar.jpg"), picture)) {
            const QImage image = QImage::fromData(picture.data(),
                                                  static_cast<int>(picture.size()));
            if (!image.isNull()) {
                setImage(QPixmap::fromImage(image).scaled(64, 64, Qt::IgnoreAspectRatio,
                                                          Qt::SmoothTransformation));
            }
        }
    }

    forced_uuid = Common::UUID{link.account_uuid};
    forced_name = QString::fromStdString(link.name);
    return true;
}

bool NewUserDialog::ApplyCloudProfile() {
    if (cloud == nullptr || provider == nullptr) {
        return false;
    }

    const Core::Cloud::ProviderConfig config = provider->Config();

    if (!Core::Cloud::ProviderIsAvailable(config.kind)) {
        const QString name = username_text.trimmed();
        if (name.isEmpty()) {
            QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                                   tr("Give the profile a name first."));
            return false;
        }

        if (!QmlMessageBox::Question(
                this, tr("Cloud shared profile"),
                tr("%1 is not wired to the sync engine yet, so this profile's saves stay on this "
                   "device for now. Create it anyway?")
                    .arg(QString::fromUtf8(Core::Cloud::ProviderDisplayName(config.kind))))) {
            return false;
        }

        Core::Cloud::CloudProfileLink link{};
        const Core::Cloud::Status added = cloud->AddProviderLink(
            config, name.toStdString(), link,
            pending_account_uuid ? *pending_account_uuid : std::string{});
        if (!added) {
            QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                                   QString::fromStdString(added.message));
            return false;
        }

        forced_uuid = Common::UUID{link.account_uuid};
        forced_name = QString::fromStdString(link.name);
        return true;
    }

    if (!config.IsLocal()) {
        return ApplyRemoteProfile(config);
    }

    const fs::path root = Core::Cloud::PathFromUtf8(config.path);

    Core::Cloud::Profile profile{};
    const Core::Cloud::Status existing = cloud->ReadProfileAt(root, profile);

    bool create = false;
    std::string name;
    if (existing) {
        name = profile.name;
    } else if (existing.error == Core::Cloud::Error::NotFound) {
        create = true;
        name = username_text.trimmed().toStdString();
    } else {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               QString::fromStdString(existing.message));
        return false;
    }

    Core::Cloud::CloudProfileLink link{};
    const Core::Cloud::Status added = cloud->AddProfile(
        root, create, name, link,
        create && pending_account_uuid ? *pending_account_uuid : std::string{}, config);
    if (!added) {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               QString::fromStdString(added.message));
        return false;
    }

    if (create && !isDefaultAvatar()) {
        QByteArray encoded;
        QBuffer buffer{&encoded};
        buffer.open(QIODevice::WriteOnly);
        if (m_pixmap.save(&buffer, "JPEG", 100)) {
            const auto* bytes = reinterpret_cast<const u8*>(encoded.constData());
            const std::span<const u8> avatar_bytes{bytes, static_cast<size_t>(encoded.size())};
            if (!Core::Cloud::SaveProfileAvatar(root, avatar_bytes)) {
                LOG_WARNING(Frontend, "cloud: cannot write the profile picture to {}",
                            Core::Cloud::PathToUtf8(root));
            }
        }
    }

    if (link.account_uuid.size() != 32) {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               tr("The profile has no usable account id."));
        return false;
    }

    const Common::UUID uuid{link.account_uuid};
    if (uuid.IsInvalid()) {
        QmlMessageBox::Warning(this, tr("Cloud shared profile"),
                               tr("The profile has no usable account id."));
        return false;
    }

    forced_uuid = uuid;
    forced_name = QString::fromStdString(link.name);
    return true;
}

void NewUserDialog::accept() {
    if (IsCloudMode() && !ApplyCloudProfile()) {
        return;
    }
    QDialog::accept();
}
