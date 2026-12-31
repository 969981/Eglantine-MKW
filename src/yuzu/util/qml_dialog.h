// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDialog>
#include <QString>
#include <QUrl>

class QEvent;
class QQuickWidget;
class SettingsTheme;

class QmlDialog : public QDialog {
    Q_OBJECT

public:
    explicit QmlDialog(QWidget* parent);
    ~QmlDialog() override;

    [[nodiscard]] QQuickWidget* View() const {
        return view;
    }

protected:
    void Expose(const QString& name, QObject* object);
    void LoadQml(const QUrl& source);
    void FitToContents();
    void changeEvent(QEvent* event) override;
    [[nodiscard]] SettingsTheme* Theme() const { return theme; }

private:
    void RefreshPalette();

    SettingsTheme* theme;
    QQuickWidget* view;
};
