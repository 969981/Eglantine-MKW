# SPDX-FileCopyrightText: Copyright 2025 crueter
# SPDX-License-Identifier: LGPL-3.0-or-later

option(USE_CCACHE "Use ccache for compilation" OFF)
set(CCACHE_PATH "ccache" CACHE STRING "Path to ccache binary")
if(USE_CCACHE)
    find_program(CCACHE_BINARY ${CCACHE_PATH})
    if(CCACHE_BINARY)
        message(STATUS "[UseCcache] Found ccache at: ${CCACHE_BINARY}")
        execute_process(COMMAND "${CCACHE_BINARY}" --version
            OUTPUT_VARIABLE CCACHE_VERSION_OUTPUT ERROR_QUIET)
        string(REGEX MATCH "^ccache version ([0-9]+[.][0-9]+)" _ "${CCACHE_VERSION_OUTPUT}")
        set(CCACHE_VERSION "${CMAKE_MATCH_1}")
        get_filename_component(CCACHE_BINARY_REAL "${CCACHE_BINARY}" REALPATH)
        foreach(lang IN ITEMS C CXX)
            get_filename_component(CCACHE_COMPILER_REAL "${CMAKE_${lang}_COMPILER}" REALPATH)
            if(CCACHE_VERSION VERSION_GREATER_EQUAL 4.8 AND
               NOT CCACHE_COMPILER_REAL STREQUAL CCACHE_BINARY_REAL)
                set(CMAKE_${lang}_COMPILER_LAUNCHER "${CCACHE_BINARY}"
                    "base_dir=${CMAKE_SOURCE_DIR}" hash_dir=false compiler_check=content)
            else()
                set(CMAKE_${lang}_COMPILER_LAUNCHER "${CMAKE_COMMAND}" -E env
                    "CCACHE_BASEDIR=${CMAKE_SOURCE_DIR}"
                    CCACHE_NOHASHDIR=true CCACHE_COMPILERCHECK=content)
                if(NOT CCACHE_COMPILER_REAL STREQUAL CCACHE_BINARY_REAL)
                    list(APPEND CMAKE_${lang}_COMPILER_LAUNCHER "${CCACHE_BINARY}")
                endif()
            endif()
        endforeach()
    else()
        message(WARNING "[UseCcache] USE_CCACHE enabled, but no "
            "executable found at: ${CCACHE_PATH}; building without a cache")
    endif()
    if(WIN32)
        string(REPLACE "/Zi" "/Z7" CMAKE_CXX_FLAGS_DEBUG
            "${CMAKE_CXX_FLAGS_DEBUG}")
        string(REPLACE "/Zi" "/Z7" CMAKE_C_FLAGS_DEBUG
            "${CMAKE_C_FLAGS_DEBUG}")
        string(REPLACE "/Zi" "/Z7" CMAKE_CXX_FLAGS_RELWITHDEBINFO
            "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
        string(REPLACE "/Zi" "/Z7" CMAKE_C_FLAGS_RELWITHDEBINFO
            "${CMAKE_C_FLAGS_RELWITHDEBINFO}")
    endif()
endif()
