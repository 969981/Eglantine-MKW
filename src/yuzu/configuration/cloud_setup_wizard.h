// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <QDialog>

class CloudProviderForm;
class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QStackedWidget;
class QWidget;

namespace Core {
class System;
}

namespace Core::Cloud {
class Manager;
}

class CloudSetupWizard : public QDialog {
    Q_OBJECT

public:
    explicit CloudSetupWizard(Core::System& system, Core::Cloud::Manager& cloud,
                              QWidget* parent = nullptr);
    ~CloudSetupWizard() override;

private:
    enum class Mode {
        SharedProfile,
        Backup,
    };

    enum class Page {
        Purpose,
        SharedConnection,
        SharedDetails,
        BackupConnection,
        BackupDetails,
    };

    struct ModeFlow;

    QWidget* BuildPurposePage();
    QWidget* BuildConnectionPage(ModeFlow& flow, Mode mode);
    QWidget* BuildSharedDetailsPage(ModeFlow& flow);
    QWidget* BuildBackupDetailsPage(ModeFlow& flow);

    void BuildSteps();
    void GoToStep(std::size_t index);
    void GoToPage(Page page);
    void AdjustSize();
    void UpdateButtons();
    void UpdateConnectionHint(ModeFlow& flow);
    void PopulateDetails(ModeFlow& flow);
    void ResetProbe(ModeFlow& flow);
    bool ProbeConnection(ModeFlow& flow);
    bool ProfileNameValid(const ModeFlow& flow) const;
    bool BackupNameValid(const ModeFlow& flow) const;
    bool ApplySharedProfile(ModeFlow& flow, QString& summary);
    bool ApplyBackup(ModeFlow& flow, QString& summary);
    void FinishWizard();
    void OnNext();
    void OnBack();
    void OnTestConnection(ModeFlow& flow);

    Core::System& system;
    Core::Cloud::Manager& cloud;
    Page page_{Page::Purpose};
    std::unique_ptr<ModeFlow> shared_flow_;
    std::unique_ptr<ModeFlow> backup_flow_;
    std::vector<Page> steps_;
    std::size_t step_index_{};

    QStackedWidget* pages_{};
    QCheckBox* shared_check_{};
    QCheckBox* backup_check_{};
    QPushButton* back_button_{};
    QPushButton* next_button_{};
};
