// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "common/crash_diagnostics.h"
#include "common/crash_record.h"
#include "common/scope_exit.h"
#include "tests/temp_path.h"

namespace {

std::string ReadRecord() {
    std::ifstream file{Common::CrashRecord::CurrentPath()};
    REQUIRE(file.good());
    return {std::istreambuf_iterator<char>{file}, {}};
}

}

TEST_CASE("NVN lost submit diagnostics survive allocation ring wrap", "[common]") {
    namespace Record = Common::CrashRecord;
    namespace Diagnostics = Common::CrashDiagnostics;
    const Tests::TempDir dir{"nvn-loss-diagnostics"};
    REQUIRE_FALSE(Record::IsEnabled());
    SCOPE_EXIT {
        Record::Clear();
        Record::Disable();
        Diagnostics::Reset();
    };
    Record::Enable(dir.Path());
    REQUIRE(Record::IsEnabled());
    Diagnostics::RecordApiFailure("vkCreateImage", "VK_ERROR_OUT_OF_DEVICE_MEMORY", 123);
    Diagnostics::RecordGpuSubmitFailure(1354, "VK_ERROR_DEVICE_LOST");
    auto breadcrumbs = Diagnostics::RecentGpuBreadcrumbs();
    REQUIRE(breadcrumbs.size() == 1);
    CHECK(breadcrumbs.front().tick == 1354);
    for (u64 i = 0; i < 100; ++i) {
        Diagnostics::RecordGpuAllocation("vkCreateBuffer", "VK_SUCCESS", i + 1);
    }
    Diagnostics::RecordApiFailure("vkAllocateMemory", "VK_ERROR_OUT_OF_HOST_MEMORY", 456);
    breadcrumbs = Diagnostics::RecentGpuBreadcrumbs();
    REQUIRE(breadcrumbs.size() == Diagnostics::MaxGpuBreadcrumbs);
    CHECK(breadcrumbs.front().kind == Diagnostics::GpuBreadcrumbKind::Submit);
    CHECK(breadcrumbs.front().tick == 1354);
    CHECK(breadcrumbs.back().size_bytes == 100);
    auto api = Diagnostics::LastApiFailure();
    REQUIRE(api.has_value());
    CHECK(std::string_view{api->api.data()} == "vkQueueSubmit");
    CHECK(std::string_view{api->result.data()} == "VK_ERROR_DEVICE_LOST");
    CHECK(api->allocation_bytes == 0);
    Diagnostics::Reset();
    CHECK(Diagnostics::RecentGpuBreadcrumbs().empty());
    CHECK_FALSE(Diagnostics::LastApiFailure().has_value());
    Record::Disable();
    Diagnostics::RecordGpuSubmitFailure(1355, "VK_ERROR_DEVICE_LOST");
    CHECK(Diagnostics::RecentGpuBreadcrumbs().empty());
    CHECK_FALSE(Diagnostics::LastApiFailure().has_value());
}

TEST_CASE("Early NVN device loss retains first source and late GPU fault", "[common]") {
    namespace Record = Common::CrashRecord;
    const Tests::TempDir dir{"nvn-first-failure"};
    REQUIRE_FALSE(Record::IsEnabled());
    Record::Enable(dir.Path());
    REQUIRE(Record::IsEnabled());
    SCOPE_EXIT {
        Record::Clear();
        Record::Disable();
    };
    Record::NoteDeviceLost();
    Record::MarkShutdownRequested();
    Record::MarkForceStop();
    Record::Write({.kind = Record::Kind::DeviceLost,
                   .code = "device_lost",
                   .where = "reporter.cpp",
                   .thread = "NvnLossReport",
                   .frames = {},
                   .threads = {},
                   .gpu_fault = "unavailable"});
    auto text = ReadRecord();
    CHECK(text.find("first_where crash_diagnostics.cpp\n") != std::string::npos);
    CHECK(text.find("first_gpu_fault unavailable\n") != std::string::npos);
    CHECK(text.find("\nthread NvnLossReport\n") != std::string::npos);
    CHECK(text.find("after_shutdown\n") != std::string::npos);
    Record::Clear();
    Record::Enable(dir.Path());
    Record::Write({.kind = Record::Kind::Freeze,
                   .code = "freeze",
                   .where = "earlier.cpp",
                   .frames = {},
                   .threads = {}});
    Record::NoteDeviceLost();
    Record::Write({.kind = Record::Kind::DeviceLost,
                   .code = "device_lost",
                   .frames = {},
                   .threads = {},
                   .gpu_fault = "unavailable"});
    text = ReadRecord();
    CHECK(text.find("first_kind freeze\n") != std::string::npos);
    CHECK(text.find("first_where earlier.cpp\n") != std::string::npos);
    CHECK(text.find("first_gpu_fault") == std::string::npos);
}
