# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne build helpers.
# Adapted from the CMake file of the author's own earlier project, for convention
# consistency (scoped source globbing, warning flags, sanitizer flags).

function(Target_Set_Warnings TARGET_SET_WARNINGS_TARGET ENABLED ENABLED_AS_ERRORS)

    if (NOT ${ENABLED})
        message("Warnings disabled for target: ${TARGET_SET_WARNINGS_TARGET}")
        return()
    endif()

    set(MSVC_WARNINGS
            /W4
            /permissive-
    )

    set(CLANG_WARNINGS
            -Wall
            -Wextra
            -Wpedantic
    )

    set(GCC_WARNINGS ${CLANG_WARNINGS})

    if (${ENABLED_AS_ERRORS})
        list(APPEND MSVC_WARNINGS /WX)
        list(APPEND CLANG_WARNINGS -Werror)
        list(APPEND GCC_WARNINGS -Werror)
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
        set(WARNINGS ${MSVC_WARNINGS})
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(WARNINGS ${CLANG_WARNINGS})
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        set(WARNINGS ${GCC_WARNINGS})
    endif()

    target_compile_options(${TARGET_SET_WARNINGS_TARGET} PRIVATE ${WARNINGS})
    message(STATUS "Warnings enabled for target: ${TARGET_SET_WARNINGS_TARGET}")
    message(STATUS " - Warnings: ${WARNINGS}")

endfunction(Target_Set_Warnings)


function(Add_Sanitizer_Flags)

    if (NOT ${ENABLE_SANITIZE_ADDR} AND NOT ${ENABLE_SANITIZE_UNDEF})
        message(STATUS "Sanitizers disabled")
        return()
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        add_compile_options("-fno-omit-frame-pointer")
        add_link_options("-fno-omit-frame-pointer")

        if (${ENABLE_SANITIZE_ADDR})
            add_compile_options("-fsanitize=address")
            add_link_options("-fsanitize=address")
        endif()

        if (${ENABLE_SANITIZE_UNDEF})
            add_compile_options("-fsanitize=undefined")
            add_link_options("-fsanitize=undefined")
        endif()

    elseif(CMAKE_CXX_COMPILER_ID MATCHES "MSVC")

        if (${ENABLE_SANITIZE_ADDR})
            add_compile_options("/fsanitize=address")
            add_link_options("/fsanitize=address")
        endif()

        if (${ENABLE_SANITIZE_UNDEF})
            message(WARNING "Undefined sanitizer not supported for MSVC")
        endif()

    else()
        message(WARNING "Sanitizers not supported for this compiler")
        return()
    endif()

    message(STATUS "Sanitizers enabled")

endfunction(Add_Sanitizer_Flags)


# FN_Collect_Sources — glob sources from an explicit list of directories.
#
# Usage:
#   FN_Collect_Sources(MY_SOURCES MY_HEADERS
#       DIRS dir1 dir2 ...
#       [EXTRA_SOURCES file ...]   # files always prepended (e.g. main.cpp at src root)
#   )
#
# Directories NOT listed are NOT compiled. Uses CONFIGURE_DEPENDS so CMake
# re-configures when files are added/removed.
#
function(FN_Collect_Sources OUT_SOURCES OUT_HEADERS)
    cmake_parse_arguments(ARGS "" "" "DIRS;EXTRA_SOURCES" ${ARGN})

    set(_sources "")
    set(_headers "")

    foreach(_dir ${ARGS_DIRS})
        file(GLOB_RECURSE _s CONFIGURE_DEPENDS "${_dir}/*.cpp")
        file(GLOB_RECURSE _h CONFIGURE_DEPENDS
            "${_dir}/*.hpp"
            "${_dir}/*.h"
            "${_dir}/*.inl"
        )
        list(APPEND _sources ${_s})
        list(APPEND _headers ${_h})
    endforeach()

    if(ARGS_EXTRA_SOURCES)
        list(PREPEND _sources ${ARGS_EXTRA_SOURCES})
    endif()

    set(${OUT_SOURCES} ${_sources} PARENT_SCOPE)
    set(${OUT_HEADERS} ${_headers} PARENT_SCOPE)
endfunction()
