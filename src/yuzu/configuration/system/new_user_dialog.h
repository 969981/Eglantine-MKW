// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <vector>

#include <QPixmap>
#include <QString>

#include "common/uuid.h"
#include "core/cloud/provider.h"
#include "core/file_sys/vfs/vfs_types.h"
#include "yuzu/util/qml_dialog.h"

class CloudProviderForm;
class ProfileAvatarDialog;
class ImageStoreProvider;

struct User {
    QString username;
    Common::UUID uuid;
    QPixmap pixmap;
};

namespace Core::Cloud {
class Manager;
}

class NewUserDialog : public QmlDialog {
    Q_OBJECT
    Q_PROPERTY(bool isDefaultAvatar READ isDefaultAvatar WRITE setIsDefaultAvatar NOTIFY
                   isDefaultAvatarChanged FINAL)
    Q_PROPERTY(QString uuid READ uuid WRITE setUuid NOTIFY userChanged)
    Q_PROPERTY(QString username READ username WRITE setUsername NOTIFY userChanged)
    Q_PROPERTY(bool editing READ editing CONSTANT)
    Q_PROPERTY(bool uuidValid READ uuidValid NOTIFY userChanged)
    Q_PROPERTY(bool usernameValid READ usernameValid NOTIFY userChanged)
    Q_PROPERTY(QString uuidToolTip READ uuidToolTip NOTIFY userChanged)
    Q_PROPERTY(QString usernameToolTip READ usernameToolTip NOTIFY userChanged)
    Q_PROPERTY(QString imageSource READ imageSource NOTIFY imageChanged)
    Q_PROPERTY(bool cloudAvailable READ cloudAvailable CONSTANT)
    Q_PROPERTY(bool cloudMode READ cloudMode WRITE setCloudMode NOTIFY cloudChanged)
    Q_PROPERTY(bool cloudReady READ cloudReady NOTIFY cloudChanged)
    Q_PROPERTY(QString cloudStatus READ cloudStatus NOTIFY cloudChanged)
    Q_PROPERTY(QString cloudLocation READ cloudLocation NOTIFY cloudChanged)
    Q_PROPERTY(QString uuidHint READ uuidHint NOTIFY cloudChanged)
    Q_PROPERTY(bool usernameLocked READ usernameLocked NOTIFY cloudChanged)
    Q_PROPERTY(bool imageControlsEnabled READ imageControlsEnabled NOTIFY cloudChanged)
    Q_PROPERTY(bool canAccept READ canAccept NOTIFY userChanged)

public:
    explicit NewUserDialog(QWidget* parent = nullptr);
    explicit NewUserDialog(Core::Cloud::Manager& cloud, QWidget* parent = nullptr);
    explicit NewUserDialog(Common::UUID uuid, const std::string& username, const QString& title,
                           QWidget* parent = nullptr);
    ~NewUserDialog() override;

    void accept() override;

    bool isDefaultAvatar() const;
    void setIsDefaultAvatar(bool newIsDefaultAvatar);

    [[nodiscard]] QString uuid() const {
        return uuid_text;
    }
    void setUuid(const QString& text);
    [[nodiscard]] QString username() const {
        return username_text;
    }
    void setUsername(const QString& text);
    [[nodiscard]] bool editing() const {
        return m_editing;
    }
    [[nodiscard]] bool uuidValid() const;
    [[nodiscard]] bool usernameValid() const;
    [[nodiscard]] QString uuidToolTip() const;
    [[nodiscard]] QString usernameToolTip() const;
    [[nodiscard]] QString imageSource() const;
    [[nodiscard]] bool cloudAvailable() const {
        return cloud != nullptr;
    }
    [[nodiscard]] bool cloudMode() const {
        return cloud_mode_;
    }
    void setCloudMode(bool enabled);
    [[nodiscard]] bool cloudReady() const {
        return cloud_ready_;
    }
    [[nodiscard]] QString cloudStatus() const {
        return cloud_status_;
    }
    [[nodiscard]] QString cloudLocation() const;
    [[nodiscard]] QString uuidHint() const {
        return uuid_hint_;
    }
    [[nodiscard]] bool usernameLocked() const {
        return username_locked_;
    }
    [[nodiscard]] bool imageControlsEnabled() const {
        return image_controls_enabled_;
    }
    [[nodiscard]] bool canAccept() const;

    Q_INVOKABLE void configureCloudLocation();

    static QString GetImagePath(const Common::UUID& uuid);
    static QPixmap GetIcon(const Common::UUID& uuid);
    static QPixmap DefaultAvatar();

private:
    QPixmap m_pixmap;
    QString uuid_text;
    QString username_text;
    ImageStoreProvider* images;
    int image_revision{};

    ProfileAvatarDialog* avatar_dialog;

    bool m_isDefaultAvatar = true;
    bool m_editing = false;

    Core::Cloud::Manager* cloud = nullptr;
    CloudProviderForm* provider = nullptr;
    std::optional<Common::UUID> forced_uuid;
    std::optional<std::string> pending_account_uuid;
    QString forced_name;
    bool cloud_mode_ = false;
    bool cloud_ready_ = true;
    bool cloud_state_active_ = false;
    bool username_locked_ = false;
    bool image_controls_enabled_ = true;
    bool updating_cloud_ = false;
    QString cloud_status_;
    QString uuid_hint_;

    void setup(Common::UUID uuid, const std::string& username, const QString& title);
    bool LoadAvatarData();
    std::vector<uint8_t> DecompressYaz0(const FileSys::VirtualFile& file);
    [[nodiscard]] bool UsernameShapeValid() const;
    [[nodiscard]] bool IsCloudMode() const;
    void UpdateCloudState();
    bool ApplyCloudProfile();
    bool ApplyRemoteProfile(const Core::Cloud::ProviderConfig& config);
    void SetImageControlsEnabled(bool enabled);

public slots:
    void setImage(const QPixmap& pixmap);
    void selectImage();
    void setAvatar();

    void revertImage();

    void generateUUID();

    void dispatchUser();

signals:
    void isDefaultAvatarChanged(bool isDefaultAvatar);
    void userAdded(User user);
    void userChanged();
    void imageChanged();
    void cloudChanged();
};
