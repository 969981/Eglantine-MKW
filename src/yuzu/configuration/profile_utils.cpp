// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/profile_utils.h"

#include "qt_common/config/uisettings.h"
#include "core/core.h"
#include "core/hle/service/acc.h"

void ApplyProfilePickerDefault(const Core::System& system) {
    if (UISettings::values.profile_picker_defaulted.GetValue()) {
        return;
    }
    if (system.GetProfileManager().GetUserCount() <= 1) {
        return;
    }

    UISettings::values.show_profile_picker = true;
    UISettings::values.profile_picker_defaulted = true;
}
