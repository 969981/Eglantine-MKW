// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class TestNewUserModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString uuid READ uuid CONSTANT)
    Q_PROPERTY(QString username READ username CONSTANT)
    Q_PROPERTY(bool editing READ editing CONSTANT)
    Q_PROPERTY(bool uuidValid READ uuidValid CONSTANT)
    Q_PROPERTY(bool usernameValid READ usernameValid CONSTANT)
    Q_PROPERTY(QString uuidToolTip READ uuidToolTip CONSTANT)
    Q_PROPERTY(QString usernameToolTip READ usernameToolTip CONSTANT)
    Q_PROPERTY(QString imageSource READ imageSource CONSTANT)
    Q_PROPERTY(bool isDefaultAvatar READ isDefaultAvatar CONSTANT)
    Q_PROPERTY(bool cloudAvailable READ cloudAvailable CONSTANT)
    Q_PROPERTY(bool cloudMode READ cloudMode WRITE setCloudMode NOTIFY cloudChanged)
    Q_PROPERTY(bool cloudReady READ cloudReady CONSTANT)
    Q_PROPERTY(QString cloudStatus READ cloudStatus CONSTANT)
    Q_PROPERTY(QString cloudLocation READ cloudLocation CONSTANT)
    Q_PROPERTY(QString uuidHint READ uuidHint CONSTANT)
    Q_PROPERTY(bool usernameLocked READ usernameLocked CONSTANT)
    Q_PROPERTY(bool imageControlsEnabled READ imageControlsEnabled CONSTANT)
    Q_PROPERTY(bool canAccept READ canAccept CONSTANT)

public:
    explicit TestNewUserModel(QObject* parent = nullptr) : QObject{parent} {}

    [[nodiscard]] QString uuid() const {
        return QStringLiteral("62C76D17A5650644B56565AD2E4C4E4C");
    }
    [[nodiscard]] QString username() const {
        return QStringLiteral("Eglantine");
    }
    [[nodiscard]] bool editing() const {
        return false;
    }
    [[nodiscard]] bool uuidValid() const {
        return true;
    }
    [[nodiscard]] bool usernameValid() const {
        return true;
    }
    [[nodiscard]] QString uuidToolTip() const {
        return {};
    }
    [[nodiscard]] QString usernameToolTip() const {
        return {};
    }
    [[nodiscard]] QString imageSource() const {
        return {};
    }
    [[nodiscard]] bool isDefaultAvatar() const {
        return true;
    }
    [[nodiscard]] bool cloudAvailable() const {
        return false;
    }
    [[nodiscard]] bool cloudMode() const {
        return cloud_mode;
    }
    void setCloudMode(bool enabled) {
        if (cloud_mode == enabled) {
            return;
        }
        cloud_mode = enabled;
        emit cloudChanged();
    }
    [[nodiscard]] bool cloudReady() const {
        return true;
    }
    [[nodiscard]] QString cloudStatus() const {
        return {};
    }
    [[nodiscard]] QString cloudLocation() const {
        return {};
    }
    [[nodiscard]] QString uuidHint() const {
        return QStringLiteral("UUID must be 32 hex characters (0-9, A-F)");
    }
    [[nodiscard]] bool usernameLocked() const {
        return false;
    }
    [[nodiscard]] bool imageControlsEnabled() const {
        return true;
    }
    [[nodiscard]] bool canAccept() const {
        return uuidValid() && usernameValid();
    }

    Q_INVOKABLE void configureCloudLocation() {}
    Q_INVOKABLE void generateUUID() {}
    Q_INVOKABLE void selectImage() {}
    Q_INVOKABLE void setAvatar() {}
    Q_INVOKABLE void revertImage() {}

signals:
    void userChanged();
    void isDefaultAvatarChanged(bool isDefaultAvatar);
    void imageChanged();
    void cloudChanged();

private:
    bool cloud_mode{};
};

class TestRecommendedModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList rows READ rows CONSTANT)
    Q_PROPERTY(bool hasChanges READ hasChanges CONSTANT)
    Q_PROPERTY(bool anySelected READ anySelected CONSTANT)

public:
    explicit TestRecommendedModel(QObject* parent = nullptr) : QObject{parent} {}

    [[nodiscard]] QVariantList rows() const {
        QVariantList list;
        for (int i = 0; i < 12; ++i) {
            list.append(QVariantMap{
                {QStringLiteral("key"), QStringLiteral("setting%1").arg(i)},
                {QStringLiteral("label"), QStringLiteral("Recommended setting %1").arg(i)},
                {QStringLiteral("current"), QStringLiteral("Current")},
                {QStringLiteral("recommended"), QStringLiteral("Recommended")},
                {QStringLiteral("alreadySet"), i >= 6},
                {QStringLiteral("checked"), i < 6},
            });
        }
        return list;
    }
    [[nodiscard]] bool hasChanges() const {
        return true;
    }
    [[nodiscard]] bool anySelected() const {
        return true;
    }

    Q_INVOKABLE bool isActive(int index) const {
        return index >= 0 && index < 6;
    }
    Q_INVOKABLE void setChecked(int, bool) {}

signals:
    void rowsChanged();
    void selectionChanged();
};

class TestRecommendedDialog : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString gameName READ gameName CONSTANT)
    Q_PROPERTY(bool canSave READ canSave CONSTANT)
    Q_PROPERTY(bool saveForGame READ saveForGame WRITE setSaveForGame NOTIFY optionsChanged)
    Q_PROPERTY(bool skipPrompt READ skipPrompt WRITE setSkipPrompt NOTIFY optionsChanged)

public:
    explicit TestRecommendedDialog(QObject* parent = nullptr) : QObject{parent} {}

    [[nodiscard]] QString gameName() const {
        return QStringLiteral("Mario Kart World");
    }
    [[nodiscard]] bool canSave() const {
        return true;
    }
    [[nodiscard]] bool saveForGame() const {
        return save_for_game;
    }
    void setSaveForGame(bool value) {
        save_for_game = value;
        emit optionsChanged();
    }
    [[nodiscard]] bool skipPrompt() const {
        return skip_prompt;
    }
    void setSkipPrompt(bool value) {
        skip_prompt = value;
        emit optionsChanged();
    }

    Q_INVOKABLE void apply() {
        ++apply_calls;
    }
    Q_INVOKABLE void keep() {
        ++keep_calls;
    }

    int apply_calls{};
    int keep_calls{};

signals:
    void optionsChanged();

private:
    bool save_for_game{};
    bool skip_prompt{};
};

class TestChatModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString chatHtml READ chatHtml CONSTANT)
    Q_PROPERTY(QVariantList members READ members CONSTANT)
    Q_PROPERTY(bool enabled READ isEnabled CONSTANT)
    Q_PROPERTY(QString message READ message WRITE setMessage NOTIFY messageChanged)
    Q_PROPERTY(int maxMessageSize READ maxMessageSize CONSTANT)

public:
    explicit TestChatModel(QObject* parent = nullptr) : QObject{parent} {}

    [[nodiscard]] QString chatHtml() const {
        return {};
    }
    [[nodiscard]] QVariantList members() const {
        return member_list;
    }
    [[nodiscard]] bool isEnabled() const {
        return true;
    }
    [[nodiscard]] QString message() const {
        return message_;
    }
    void setMessage(const QString& value) {
        message_ = value;
        emit messageChanged();
    }
    [[nodiscard]] int maxMessageSize() const {
        return 500;
    }

    Q_INVOKABLE void sendChat() {}
    Q_INVOKABLE void openMemberMenu(int, qreal, qreal) {}

    QVariantList member_list;

signals:
    void messageChanged();

private:
    QString message_;
};

class QmlDialogsUiTest : public QObject {
    Q_OBJECT

private slots:
    void newUserFitsContent();
    void setPlayTimeLoadsAndSplitsTime();
    void setPlayTimeClampsAndReportsMaximum();
    void setPlayTimeEscapeRejects();
    void aboutShowsBuildAndAccepts();
    void dependenciesListsEveryDependency();
    void touchscreenAdvancedRestoresAndApplies();
    void tasDialogLoadsAndApplies();
    void mousePanningClampsAndRestoresDefaults();
    void sequenceDialogCapturesFirstCombination();
    void limitableInputStripsInvalidCharacters();
    void installDialogReturnsCheckedFiles();
    void checklistReturnsTicks();
    void iconCropKeepsSquareInside();
    void modSelectReturnsCheckedMods();
    void messageDialogChoosesAndCancels();
    void decoratedMessageBoxInsetsViewFromCorners();
    void plainDialogPreparesTranslucencyBeforeChildren();
    void passwordPromptReturnsInput();
    void messageBoxMapsStandardButtons();
    void messageBoxCheckBoxReportsState();
    void messageBoxPromptsReturnInput();
    void iconChoiceSkipsUnreadableImages();
    void progressDialogBehavesLikeQProgressDialog();
    void recommendedSettingsActionsStayReachable();
    void lobbyModelFiltersAndSorts();
    void chatRoomShowsMemberAvatar();
};
