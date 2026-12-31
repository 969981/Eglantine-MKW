# SPDX-FileCopyrightText: Copyright 2025 crueter
# SPDX-License-Identifier: LGPL-3.0-or-later

option(USE_FASTER_LINKER "Attempt to use a faster linker program" OFF)

if (USE_FASTER_LINKER AND NOT MSVC)
    macro(find_linker ld)
        find_program(LINKER_${ld} ld.${ld})
        if (LINKER_${ld})
            set(LINKER ${ld})
        endif()
    endmacro()

    find_linker(lld)
    find_program(LINKER_MOLD mold)
    if (LINKER_MOLD AND CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$")
        set(LINKER mold)
    elseif (NOT LINKER AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
            CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        include(CheckLinkerFlag)
        check_linker_flag(C "-fuse-ld=lld" CLANG_C_HAS_LLD)
        check_linker_flag(CXX "-fuse-ld=lld" CLANG_CXX_HAS_LLD)
        if (CLANG_C_HAS_LLD AND CLANG_CXX_HAS_LLD)
            set(LINKER lld)
        endif()
    endif()

    if (LINKER)
        message(NOTICE "[FasterLinker] Selecting ${LINKER} as linker")
        add_link_options("-fuse-ld=${LINKER}")
    else()
        message(WARNING "[FasterLinker] No faster linker found--using default")
    endif()
endif()
