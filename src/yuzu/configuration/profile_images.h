// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

#include "common/uuid.h"

class QPixmap;

namespace ProfileImages {


[[nodiscard]] QString Path(const Common::UUID& uuid);



bool Save(const Common::UUID& uuid, const QPixmap& pixmap, QString* error = nullptr);

}
