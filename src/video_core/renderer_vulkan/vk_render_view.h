// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/engines/maxwell_3d.h"

namespace Vulkan {

struct DynamicFeatures;

void VerifyRenderViewBuild(Tegra::Engines::Maxwell3D& view, Tegra::Engines::Maxwell3D& engine,
                           const DynamicFeatures& features);

}
