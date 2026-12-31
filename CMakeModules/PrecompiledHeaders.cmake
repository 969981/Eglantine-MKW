# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

function(precompile_emulator_headers target)
    if (WIN32 AND CXX_CLANG_CL)
        get_target_property(launcher ${target} CXX_COMPILER_LAUNCHER)
        if (launcher)
            list(GET launcher 0 program)
            get_filename_component(program "${program}" NAME)
            string(TOLOWER "${program}" program)
            if (program MATCHES "^s?ccache([.]exe)?$")
                set_property(TARGET ${target} PROPERTY CXX_COMPILER_LAUNCHER "")
            endif()
        endif()
    endif()

    target_precompile_headers(${target} PRIVATE
        <algorithm> <bitset> <chrono> <condition_variable> <deque> <filesystem>
        <functional> <future> <list> <map> <memory> <mutex> <numeric> <optional>
        <queue> <random> <ranges> <set> <shared_mutex> <span> <string> <thread>
        <unordered_map> <unordered_set> <variant> <vector> <fmt/ranges.h> ${ARGN})

    get_target_property(directory ${target} SOURCE_DIR)
    get_target_property(sources ${target} SOURCES)
    list(FILTER sources INCLUDE REGEX "[.]cpp$")
    foreach(source IN LISTS sources)
        cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${directory}" NORMALIZE)
        get_source_file_property(options "${source}" TARGET_DIRECTORY ${target} COMPILE_OPTIONS)
        get_source_file_property(definitions "${source}" TARGET_DIRECTORY ${target} COMPILE_DEFINITIONS)
        if ("-fexceptions" IN_LIST options OR "-fno-exceptions" IN_LIST options OR
            (CXX_CLANG_CL AND definitions))
            set_source_files_properties("${source}" TARGET_DIRECTORY ${target}
                PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
        endif()
    endforeach()
endfunction()

set(emulator_boost_headers
    <boost/container/small_vector.hpp> <boost/container/static_vector.hpp>
    <boost/intrusive/list.hpp> <boost/unordered/unordered_flat_map.hpp>
    <boost/unordered/unordered_flat_set.hpp>)
precompile_emulator_headers(core ${emulator_boost_headers}
    <boost/heap/fibonacci_heap.hpp> <boost/intrusive/rbtree.hpp> <core/core.h>
    <core/hle/kernel/k_process.h> <core/hle/service/ipc_helpers.h>
    <core/hle/service/service.h> <core/hle/service/server_manager.h>)
precompile_emulator_headers(video_core ${emulator_boost_headers}
    <boost/icl/interval_map.hpp> <boost/icl/interval_set.hpp>
    <video_core/gpu.h> <video_core/rasterizer_interface.h>
    <shader_recompiler/frontend/ir/basic_block.h> <video_core/vulkan_common/vulkan_device.h>
    <video_core/renderer_vulkan/vk_scheduler.h> <video_core/engines/maxwell_3d.h>)
precompile_emulator_headers(video_core_nvn ${emulator_boost_headers}
    <video_core/renderer_vulkan/nvn/nvn_draw.h>)
precompile_emulator_headers(shader_recompiler ${emulator_boost_headers}
    <shader_recompiler/environment.h> <shader_recompiler/frontend/ir/ir_emitter.h>
    <shader_recompiler/backend/spirv/spirv_emit_context.h>)
precompile_emulator_headers(hid_core ${emulator_boost_headers} <boost/heap/fibonacci_heap.hpp>)
precompile_emulator_headers(input_common ${emulator_boost_headers})
precompile_emulator_headers(audio_core <boost/heap/fibonacci_heap.hpp>)
precompile_emulator_headers(common)
if (TARGET dynarmic AND ARCHITECTURE_x86_64)
    precompile_emulator_headers(dynarmic <dynarmic/backend/x64/xbyak.h>)
endif()
if (TARGET mcp)
    precompile_emulator_headers(mcp <nlohmann/json.hpp>)
endif()
if (TARGET yuzu-cmd)
    precompile_emulator_headers(yuzu-cmd)
endif()
if (TARGET yuzu)
    set(emulator_qt_headers
        <QApplication> <QDialog> <QDir> <QFile> <QLabel> <QMainWindow> <QMenu> <QPainter>
        <QSettings> <QStandardItemModel> <QThread> <QTimer> <QTreeView> <QVariant> <QWidget>)
    precompile_emulator_headers(yuzu ${emulator_qt_headers} <QQuickWidget>
        <core/core.h> <qt_common/config/uisettings.h> <qt_common/config/qt_config.h>)
    precompile_emulator_headers(qt_common ${emulator_qt_headers})
endif()
