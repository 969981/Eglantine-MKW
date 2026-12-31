// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/nx2.h"

namespace Tegra {

Nx2PageBitmap g_nx2_gpu_written_pages{};
Nx2PageBitmap g_nx2_command_list_pages{};
Nx2PageBitmap g_nx2_proven_code_pages{};
Nx2AsyncReports g_nx2_async_reports_issued{};
Nx2AsyncReports g_nx2_async_reports_completed{};
std::atomic<u64> g_nx2_async_reports_pending{};

}
