# SPDX-License-Identifier: AGPL-3.0-or-later
#####################################################################
#   KaarneNoPathDefines.cmake -- configure-time guard: no worktree/   #
#   build-root path may ever reach a compiled input.                #
#####################################################################
# THE HAZARD. kaarne's sccache fork strips every SCCACHE_BASEDIRS match
# (e.g. C:/work/proj/worktrees/*/*;C:/work/proj/build/*/* -- see
# src/kaarne/Orchestrator/Worktree.cpp kaarne_sccache_basedir_globs() and the
# preset/launcher wiring that applies it) out of BOTH the hashed compiler
# argument list AND the hashed preprocessed text
# (strip_basedirs / strip_basedirs_from_arg / the PCM hash_path fix). That is
# exactly what makes an ordinary TU's .obj shareable across worktrees -- and
# exactly what makes any compiled-in VALUE that is itself a worktree/build
# path invisible to the cache key. Worktree A compiles
# -DKAARNE_REPO_SOURCE_DIR="C:/work/proj/worktrees/A"; worktree B, same
# source, different value, hashes IDENTICALLY and gets A's .obj -- A's path
# baked into B's binary, silently, until A is deleted and B breaks in a way
# that looks nothing like a build problem.
#
# THE RULE. No compiled input may carry a worktree/build-root path: no
# compile definition, no -D in compile options/flags, no configure_file'd
# source or header. Resolve such paths at RUNTIME instead -- relative to the
# running binary (GetModuleFileNameW/argv[0]) with a plain data file placed
# next to it at build/configure time (never compiled; e.g. the
# kaarne-guard-git.sh copy next to kaarne_tests.exe), or from the launcher-
# provided KAARNE_PROJECT_ROOT/KAARNE_REPO_ROOT env vars the orchestrator
# already exports to every session and the gate protocol exports to every
# test run.
#
# THE ENFORCEMENT. kaarne_enforce_no_path_defines() runs deferred at the END
# of the top-level CMakeLists.txt (cmake_language(DEFER), so every
# add_subdirectory / CPM / FetchContent dependency has been added) and walks
# every directory and every target in the build:
#   - target COMPILE_DEFINITIONS and INTERFACE_COMPILE_DEFINITIONS
#     (imported targets too -- INTERFACE_* reaches consumers);
#   - -D/ /D tokens in target COMPILE_OPTIONS / INTERFACE_COMPILE_OPTIONS
#     (plain, split "-D" "X=v", and SHELL: forms);
#   - per-source COMPILE_DEFINITIONS / COMPILE_OPTIONS;
#   - directory COMPILE_DEFINITIONS / COMPILE_OPTIONS (add_definitions,
#     add_compile_definitions, add_compile_options);
#   - -D tokens in CMAKE_C_FLAGS / CMAKE_CXX_FLAGS (+ _DEBUG/_RELEASE/
#     _RELWITHDEBINFO/_MINSIZEREL), per directory;
#   - the CONTENT of generated inputs under CMAKE_BINARY_DIR: target
#     SOURCES that live there, and header-like files under include
#     directories that live there (configure_file outputs). _deps/ is
#     excluded (third-party source trees, never kaarne-configured).
# A value is a violation when it contains CMAKE_SOURCE_DIR or
# CMAKE_BINARY_DIR (either separator, C-escaped backslashes included,
# case-insensitive on Windows), matches any SCCACHE_BASEDIRS glob present in
# the configure environment (the SAME globs the server strips with; `*` is
# one path component, exactly the fork's own grammar), or uses a
# path-producing generator expression ($<TARGET_FILE_DIR:...> etc. -- these
# only resolve at generate time, always to a build-tree path). Any
# violation fails configure with message(FATAL_ERROR) naming every offender.
# Known limits (disclosed, not hidden): file(GENERATE) outputs do not exist
# yet at configure time and are not content-scanned; a path that reaches the
# compiler some other way (a response file, a toolchain file's own -D) is
# only caught if it lands in one of the surfaces above.
#
# THE ALLOWLIST (rare, documented exception only). On a target:
#   set_target_properties(t PROPERTIES
#       KAARNE_ALLOW_PATH_DEFINE        "NAME1;NAME2"   # define NAMES
#       KAARNE_ALLOW_PATH_DEFINE_REASON "why a runtime lookup cannot work")
# An empty reason is itself a configure error. The allowlist covers ONLY the
# target's own private surfaces (its COMPILE_DEFINITIONS, -D in its
# COMPILE_OPTIONS, its sources' properties). It never covers
# INTERFACE_COMPILE_DEFINITIONS/OPTIONS, directory-level definitions,
# CMAKE_<LANG>_FLAGS, or generated-file content: all of those reach OTHER
# targets that the allowlist entry does not name, and those targets would
# still be cache-shared.
#
# THE CACHE EXCLUSION for an allowlisted target: its C_COMPILER_LAUNCHER,
# CXX_COMPILER_LAUNCHER and RULE_LAUNCH_COMPILE are forced EMPTY, so every
# TU of that target is compiled by cl.exe directly and never reaches
# sccache -- no read, no write, no shared entry to poison or be poisoned by.
# Why this and not the alternatives:
#   - Excluding the path from SCCACHE_BASEDIRS cannot work per TU:
#     BASEDIRS is read ONCE by the shared, long-lived port-4227 server at
#     spawn time and applies to every client of every
#     worktree; there is no per-compile override, and dropping a root from
#     it would un-share every other TU in every worktree.
#   - A per-worktree "salt" (an extra define/flag carrying a non-path
#     unique token) would make correctness depend on sccache's own hashing
#     internals (which arguments are hashed vs only fed to the
#     preprocessor, what basedir stripping touches) -- the very layer that
#     produced this bug. A launcher-free compile depends on none of it.
#   - The launcher is a per-TARGET property in CMake (there is no per-source
#     launcher), so the exclusion is target-granular: put a genuinely
#     path-dependent TU in its own small OBJECT/STATIC target so only that
#     TU pays the uncached rebuild.
#
# Evidence written for tests/diagnostics: <CMAKE_BINARY_DIR>/
# kaarne-path-define-guard/last-run.txt (counts + violations + uncached
# targets). tests/path_define_guard_test.cpp asserts the real kaarne build's
# own marker AND drives tests/cmake/path_define_guard/CMakeLists.txt (a
# fixture project) through every surface above on every gate run.
#####################################################################

include_guard(GLOBAL)

# kaarne_env: tests/path_define_guard_test.cpp's copy of this module has the helper's copy beside it.
include("${CMAKE_CURRENT_LIST_DIR}/KaarneEnv.cmake")

# --- helpers --------------------------------------------------------

# Canonical comparison form: forward slashes (C-escaped "\\" first, then
# single "\"), lower-case on a Windows host (NTFS paths are case-insensitive
# and CMake/MSVC mix drive-letter case freely).
function(_kaarne_pd_normalize out value)
    string(REPLACE "\\\\" "/" _v "${value}")
    string(REPLACE "\\" "/" _v "${_v}")
    if(CMAKE_HOST_WIN32)
        string(TOLOWER "${_v}" _v)
    endif()
    set(${out} "${_v}" PARENT_SCOPE)
endfunction()

# Turns one SCCACHE_BASEDIRS entry (already normalized) into a CMake regex:
# every regex metacharacter escaped, then each `*` -> exactly one path
# component (`[^/]+`), mirroring the fork's own glob grammar (never crosses
# a separator).
function(_kaarne_pd_glob_to_regex out glob)
    string(REGEX REPLACE "/+$" "" _g "${glob}")
    string(REGEX REPLACE "([].+?^$()|[])" "\\\\\\1" _g "${_g}")
    string(REPLACE "*" "[^/]+" _g "${_g}")
    set(${out} "${_g}" PARENT_SCOPE)
endfunction()

# Sets <out> to a human-readable reason when <value> is path-valued in the
# sense above, or to "" when it is not. Reads _kaarne_pd_literal_roots /
# _kaarne_pd_glob_regexes / _kaarne_pd_glob_sources from the calling scope
# (set once by kaarne_enforce_no_path_defines).
function(_kaarne_pd_classify out value)
    set(${out} "" PARENT_SCOPE)
    if("${value}" STREQUAL "")
        return()
    endif()
    # $<TARGET_FILE_NAME:...>/$<TARGET_PDB_FILE_NAME:...> etc. are bare file
    # names (not flagged); the forms below resolve to absolute paths.
    if(value MATCHES "\\$<TARGET_(FILE|LINKER_FILE|LINKER_LIBRARY_FILE|LINKER_IMPORT_FILE|SONAME_FILE|SONAME_IMPORT_FILE|PDB_FILE|IMPORT_FILE|BUNDLE_DIR|BUNDLE_CONTENT_DIR|RUNTIME_DLLS|RUNTIME_DLL_DIRS|OBJECTS)(_DIR)?:")
        set(${out} "uses a path-producing generator expression (resolves to a build-tree path at generate time)" PARENT_SCOPE)
        return()
    endif()
    if(value MATCHES "\\$<TARGET_PROPERTY:[^>]*(SOURCE_DIR|BINARY_DIR)")
        set(${out} "uses $<TARGET_PROPERTY:...SOURCE_DIR/BINARY_DIR> (a worktree/build-tree path)" PARENT_SCOPE)
        return()
    endif()
    _kaarne_pd_normalize(_nv "${value}")
    foreach(_root IN LISTS _kaarne_pd_literal_roots)
        string(FIND "${_nv}" "${_root}" _pos)
        if(NOT _pos EQUAL -1)
            set(${out} "contains this checkout's source/build root (${_root})" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    list(LENGTH _kaarne_pd_glob_regexes _n)
    if(_n GREATER 0)
        math(EXPR _last "${_n} - 1")
        foreach(_i RANGE ${_last})
            list(GET _kaarne_pd_glob_regexes ${_i} _re)
            if(_nv MATCHES "${_re}")
                list(GET _kaarne_pd_glob_sources ${_i} _src)
                set(${out} "matches SCCACHE_BASEDIRS glob '${_src}' (stripped from sccache's hash key)" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endif()
endfunction()

# Name of a definition entry ("NAME", "NAME=VALUE", or genex-wrapped
# "$<$<CONFIG:Debug>:NAME=VALUE>"): the first identifier directly followed
# by '=' , else the bare identifier.
function(_kaarne_pd_define_name out entry)
    if(entry MATCHES "([A-Za-z_][A-Za-z0-9_]*)=")
        set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    elseif(entry MATCHES "([A-Za-z_][A-Za-z0-9_]*)>*$")
        set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    else()
        set(${out} "${entry}" PARENT_SCOPE)
    endif()
endfunction()

# Extracts the definitions carried by -D / /D tokens from a list of
# compile options (or a separate_arguments'd flags string). Handles glued
# (-DX=v, /DX=v), split (-D X=v) and SHELL:-prefixed forms. Case-sensitive
# on purpose: MSVC's /d1trimfile:<path>= (lower-case d) is NOT a define.
function(_kaarne_pd_defines_from_options out)
    set(_tokens "")
    foreach(_opt IN LISTS ARGN)
        if(_opt MATCHES "^SHELL:(.*)$")
            separate_arguments(_split NATIVE_COMMAND "${CMAKE_MATCH_1}")
            list(APPEND _tokens ${_split})
        else()
            list(APPEND _tokens "${_opt}")
        endif()
    endforeach()
    set(_defs "")
    set(_take_next OFF)
    foreach(_tok IN LISTS _tokens)
        if(_take_next)
            list(APPEND _defs "${_tok}")
            set(_take_next OFF)
        elseif(_tok STREQUAL "-D" OR _tok STREQUAL "/D")
            set(_take_next ON)
        elseif(_tok MATCHES "^[-/]D(.+)$")
            list(APPEND _defs "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    set(${out} "${_defs}" PARENT_SCOPE)
endfunction()

function(_kaarne_pd_collect_dirs out dir)
    set(_all "${dir}")
    get_property(_subs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_s IN LISTS _subs)
        _kaarne_pd_collect_dirs(_sub_all "${_s}")
        list(APPEND _all ${_sub_all})
    endforeach()
    set(${out} "${_all}" PARENT_SCOPE)
endfunction()

# --- the check ------------------------------------------------------

# Appends to _kaarne_pd_violations / _kaarne_pd_violation_count /
# _kaarne_pd_allowed_hits / _kaarne_pd_defs_checked in the CALLER's scope (the
# enforcement function). A function, not a macro, on purpose: macro
# argument substitution re-parses values, which mangles exactly the
# backslash-form Windows paths this guard has to see verbatim.
function(_kaarne_pd_check_defines where allow_names_var allowable)
    set(_viol "${_kaarne_pd_violations}")
    set(_count ${_kaarne_pd_violation_count})
    set(_allowed "${_kaarne_pd_allowed_hits}")
    set(_checked ${_kaarne_pd_defs_checked})
    foreach(_def IN LISTS ARGN)
        math(EXPR _checked "${_checked} + 1")
        # Opt-in inventory dump (env, so it never lands in CMakeCache):
        # KAARNE_PATH_DEFINE_AUDIT=1 cmake ... prints every value checked.
        kaarne_env(PATH_DEFINE_AUDIT _audit)
        if("${_audit}")
            message(STATUS "[KAARNE-PATH-DEFINE audit] ${where}: ${_def}")
        endif()
        _kaarne_pd_classify(_why "${_def}")
        if(NOT "${_why}" STREQUAL "")
            _kaarne_pd_define_name(_dname "${_def}")
            set(_is_allowed OFF)
            if(allowable AND "${_dname}" IN_LIST ${allow_names_var})
                set(_is_allowed ON)
            endif()
            if(_is_allowed)
                list(APPEND _allowed "${where}: ${_dname}")
            else()
                string(APPEND _viol "\n  - ${where}: ${_def}\n      -> ${_why}")
                math(EXPR _count "${_count} + 1")
            endif()
        endif()
    endforeach()
    set(_kaarne_pd_violations "${_viol}" PARENT_SCOPE)
    set(_kaarne_pd_violation_count ${_count} PARENT_SCOPE)
    set(_kaarne_pd_allowed_hits "${_allowed}" PARENT_SCOPE)
    set(_kaarne_pd_defs_checked ${_checked} PARENT_SCOPE)
endfunction()

# Same caller-scope contract as above, for one generated file's content.
function(_kaarne_pd_check_file_content where file)
    if("${file}" IN_LIST _kaarne_pd_scanned_files)
        return()
    endif()
    set(_scanned "${_kaarne_pd_scanned_files}")
    list(APPEND _scanned "${file}")
    set(_kaarne_pd_scanned_files "${_scanned}" PARENT_SCOPE)
    file(SIZE "${file}" _fsize)
    # Generated TUs/headers are small; anything over 4 MB under the build
    # tree is not a configure_file output worth reading.
    if(_fsize GREATER_EQUAL 4194304)
        return()
    endif()
    kaarne_env(PATH_DEFINE_AUDIT _audit)
    if("${_audit}")
        message(STATUS "[KAARNE-PATH-DEFINE audit] ${where}: content of ${file}")
    endif()
    file(READ "${file}" _content)
    _kaarne_pd_classify(_why "${_content}")
    if(NOT "${_why}" STREQUAL "")
        set(_viol "${_kaarne_pd_violations}")
        string(APPEND _viol "\n  - ${where}: generated file ${file}\n      -> ${_why}")
        math(EXPR _count "${_kaarne_pd_violation_count} + 1")
        set(_kaarne_pd_violations "${_viol}" PARENT_SCOPE)
        set(_kaarne_pd_violation_count ${_count} PARENT_SCOPE)
    endif()
endfunction()

function(kaarne_enforce_no_path_defines)
    # Roots every compiled value is checked against.
    set(_kaarne_pd_literal_roots "")
    foreach(_r IN ITEMS "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}")
        _kaarne_pd_normalize(_nr "${_r}")
        list(APPEND _kaarne_pd_literal_roots "${_nr}")
        file(REAL_PATH "${_r}" _real)
        _kaarne_pd_normalize(_nreal "${_real}")
        if(NOT _nreal STREQUAL _nr)
            list(APPEND _kaarne_pd_literal_roots "${_nreal}")
        endif()
    endforeach()
    set(_kaarne_pd_glob_regexes "")
    set(_kaarne_pd_glob_sources "")
    if(DEFINED ENV{SCCACHE_BASEDIRS} AND NOT "$ENV{SCCACHE_BASEDIRS}" STREQUAL "")
        set(_raw "$ENV{SCCACHE_BASEDIRS}")
        if(NOT CMAKE_HOST_WIN32)
            string(REPLACE ":" ";" _raw "${_raw}")
        endif()
        foreach(_g IN LISTS _raw)
            if(NOT "${_g}" STREQUAL "")
                _kaarne_pd_normalize(_ng "${_g}")
                _kaarne_pd_glob_to_regex(_re "${_ng}")
                list(APPEND _kaarne_pd_glob_regexes "${_re}")
                list(APPEND _kaarne_pd_glob_sources "${_g}")
            endif()
        endforeach()
    endif()
    _kaarne_pd_normalize(_nbin "${CMAKE_BINARY_DIR}")

    set(_kaarne_pd_violations "")
    set(_kaarne_pd_violation_count 0)
    set(_kaarne_pd_allowed_hits "")
    set(_kaarne_pd_defs_checked 0)
    set(_kaarne_pd_targets_checked 0)
    set(_kaarne_pd_scanned_files "")
    set(_kaarne_pd_uncached "")
    set(_kaarne_pd_include_dirs_seen "")
    set(_no_names "")

    _kaarne_pd_collect_dirs(_dirs "${CMAKE_SOURCE_DIR}")
    foreach(_dir IN LISTS _dirs)
        # Directory-level definitions/options: inherited by every target in
        # that directory and below -- never allowlistable.
        get_property(_ddefs DIRECTORY "${_dir}" PROPERTY COMPILE_DEFINITIONS)
        _kaarne_pd_check_defines("directory ${_dir} COMPILE_DEFINITIONS" _no_names OFF ${_ddefs})
        get_property(_dopts DIRECTORY "${_dir}" PROPERTY COMPILE_OPTIONS)
        _kaarne_pd_defines_from_options(_dodefs ${_dopts})
        _kaarne_pd_check_defines("directory ${_dir} COMPILE_OPTIONS" _no_names OFF ${_dodefs})
        foreach(_flagvar IN ITEMS CMAKE_C_FLAGS CMAKE_CXX_FLAGS
                CMAKE_C_FLAGS_DEBUG CMAKE_CXX_FLAGS_DEBUG
                CMAKE_C_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELEASE
                CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO
                CMAKE_C_FLAGS_MINSIZEREL CMAKE_CXX_FLAGS_MINSIZEREL)
            get_directory_property(_flags DIRECTORY "${_dir}" DEFINITION ${_flagvar})
            if(NOT "${_flags}" STREQUAL "")
                separate_arguments(_ftoks NATIVE_COMMAND "${_flags}")
                _kaarne_pd_defines_from_options(_fdefs ${_ftoks})
                _kaarne_pd_check_defines("${_flagvar} (directory ${_dir})" _no_names OFF ${_fdefs})
            endif()
        endforeach()

        get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        get_property(_imported DIRECTORY "${_dir}" PROPERTY IMPORTED_TARGETS)
        foreach(_t IN LISTS _targets _imported)
            math(EXPR _kaarne_pd_targets_checked "${_kaarne_pd_targets_checked} + 1")
            get_target_property(_imp ${_t} IMPORTED)

            # Allowlist (non-imported targets only).
            set(_allow "")
            set(_allowable OFF)
            if(NOT _imp)
                get_property(_allow TARGET ${_t} PROPERTY KAARNE_ALLOW_PATH_DEFINE)
                if(NOT "${_allow}" STREQUAL "")
                    get_property(_reason TARGET ${_t} PROPERTY KAARNE_ALLOW_PATH_DEFINE_REASON)
                    string(STRIP "${_reason}" _reason)
                    if("${_reason}" STREQUAL "")
                        string(APPEND _kaarne_pd_violations "\n  - target '${_t}': KAARNE_ALLOW_PATH_DEFINE (${_allow}) is set without a KAARNE_ALLOW_PATH_DEFINE_REASON -- an allowlist entry must say why a runtime lookup cannot work")
                        math(EXPR _kaarne_pd_violation_count "${_kaarne_pd_violation_count} + 1")
                    else()
                        set(_allowable ON)
                    endif()
                endif()
            endif()

            # INTERFACE surfaces: reach every consumer -- never allowlistable.
            get_property(_idefs TARGET ${_t} PROPERTY INTERFACE_COMPILE_DEFINITIONS)
            _kaarne_pd_check_defines("target '${_t}' INTERFACE_COMPILE_DEFINITIONS" _no_names OFF ${_idefs})
            get_property(_iopts TARGET ${_t} PROPERTY INTERFACE_COMPILE_OPTIONS)
            _kaarne_pd_defines_from_options(_iodefs ${_iopts})
            _kaarne_pd_check_defines("target '${_t}' INTERFACE_COMPILE_OPTIONS" _no_names OFF ${_iodefs})

            if(_imp)
                continue()
            endif()

            # Private surfaces -- allowlistable.
            list(LENGTH _kaarne_pd_allowed_hits _allowed_before)
            get_property(_tdefs TARGET ${_t} PROPERTY COMPILE_DEFINITIONS)
            _kaarne_pd_check_defines("target '${_t}' COMPILE_DEFINITIONS" _allow ${_allowable} ${_tdefs})
            get_property(_topts TARGET ${_t} PROPERTY COMPILE_OPTIONS)
            _kaarne_pd_defines_from_options(_todefs ${_topts})
            _kaarne_pd_check_defines("target '${_t}' COMPILE_OPTIONS" _allow ${_allowable} ${_todefs})

            get_property(_tsrcdir TARGET ${_t} PROPERTY SOURCE_DIR)
            get_property(_srcs TARGET ${_t} PROPERTY SOURCES)
            foreach(_src IN LISTS _srcs)
                if(_src MATCHES "\\$<")
                    continue()
                endif()
                if(IS_ABSOLUTE "${_src}")
                    set(_abs "${_src}")
                else()
                    set(_abs "${_tsrcdir}/${_src}")
                endif()
                get_property(_sdefs SOURCE "${_abs}" TARGET_DIRECTORY ${_t} PROPERTY COMPILE_DEFINITIONS)
                _kaarne_pd_check_defines("target '${_t}' source ${_src} COMPILE_DEFINITIONS" _allow ${_allowable} ${_sdefs})
                get_property(_sopts SOURCE "${_abs}" TARGET_DIRECTORY ${_t} PROPERTY COMPILE_OPTIONS)
                _kaarne_pd_defines_from_options(_sodefs ${_sopts})
                _kaarne_pd_check_defines("target '${_t}' source ${_src} COMPILE_OPTIONS" _allow ${_allowable} ${_sodefs})

                # Generated (configure_file'd) TU content under the build
                # tree -- never allowlistable.
                _kaarne_pd_normalize(_nabs "${_abs}")
                string(FIND "${_nabs}" "${_nbin}/" _inbin)
                string(FIND "${_nabs}" "${_nbin}/_deps/" _indeps)
                if(_inbin EQUAL 0 AND NOT _indeps EQUAL 0 AND EXISTS "${_abs}" AND NOT IS_DIRECTORY "${_abs}")
                    _kaarne_pd_check_file_content("target '${_t}' source" "${_abs}")
                endif()
            endforeach()

            # Allowlisted target that actually carries an allowed path
            # define: take it out of the shared compiler cache entirely
            # (see the header comment for why the launcher, not BASEDIRS).
            list(LENGTH _kaarne_pd_allowed_hits _allowed_after)
            if(_allowed_after GREATER _allowed_before)
                set_property(TARGET ${_t} PROPERTY C_COMPILER_LAUNCHER "")
                set_property(TARGET ${_t} PROPERTY CXX_COMPILER_LAUNCHER "")
                set_property(TARGET ${_t} PROPERTY RULE_LAUNCH_COMPILE "")
                list(APPEND _kaarne_pd_uncached "${_t}")
                get_property(_reason TARGET ${_t} PROPERTY KAARNE_ALLOW_PATH_DEFINE_REASON)
                message(STATUS "[KAARNE-PATH-DEFINE] target '${_t}' carries allowlisted path-valued define(s) (${_allow}) -- compiled WITHOUT the compiler launcher (never read from / written to sccache). Reason: ${_reason}")
            elseif(_allowable)
                message(WARNING "[KAARNE-PATH-DEFINE] target '${_t}' sets KAARNE_ALLOW_PATH_DEFINE (${_allow}) but carries no path-valued define by those names -- remove the stale allowlist entry.")
            endif()
        endforeach()

        # Generated headers: include directories that live inside the build
        # tree (configure_file outputs) -- never allowlistable.
        foreach(_t IN LISTS _targets)
            get_property(_incs TARGET ${_t} PROPERTY INCLUDE_DIRECTORIES)
            get_property(_iincs TARGET ${_t} PROPERTY INTERFACE_INCLUDE_DIRECTORIES)
            foreach(_inc IN LISTS _incs _iincs)
                if(_inc MATCHES "^\\$<BUILD_INTERFACE:(.*)>$")
                    set(_inc "${CMAKE_MATCH_1}")
                endif()
                if(_inc MATCHES "\\$<" OR "${_inc}" STREQUAL "")
                    continue()
                endif()
                if("${_inc}" IN_LIST _kaarne_pd_include_dirs_seen)
                    continue()
                endif()
                list(APPEND _kaarne_pd_include_dirs_seen "${_inc}")
                _kaarne_pd_normalize(_ninc "${_inc}")
                string(FIND "${_ninc}/" "${_nbin}/" _inbin)
                string(FIND "${_ninc}/" "${_nbin}/_deps/" _indeps)
                if(NOT _inbin EQUAL 0 OR _indeps EQUAL 0 OR NOT IS_DIRECTORY "${_inc}")
                    continue()
                endif()
                set(_hdr_globs "")
                foreach(_ext IN ITEMS h hh hpp hxx inl ipp inc)
                    list(APPEND _hdr_globs "${_inc}/*.${_ext}")
                endforeach()
                if(_ninc STREQUAL _nbin)
                    # The build root itself as an include dir: top level
                    # only, never recurse into CMakeFiles/_deps/objects.
                    file(GLOB _hdrs ${_hdr_globs})
                else()
                    file(GLOB_RECURSE _hdrs ${_hdr_globs})
                endif()
                foreach(_h IN LISTS _hdrs)
                    _kaarne_pd_check_file_content("include dir ${_inc} (target '${_t}')" "${_h}")
                endforeach()
            endforeach()
        endforeach()
    endforeach()

    list(LENGTH _kaarne_pd_scanned_files _files_scanned)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/kaarne-path-define-guard")
    string(REPLACE "\n" " " _viol_oneline "${_kaarne_pd_violations}")
    file(WRITE "${CMAKE_BINARY_DIR}/kaarne-path-define-guard/last-run.txt"
        "task=7655591fa06d9170a94911fb7104adb5\n"
        "targets_checked=${_kaarne_pd_targets_checked}\n"
        "definitions_checked=${_kaarne_pd_defs_checked}\n"
        "generated_files_scanned=${_files_scanned}\n"
        "sccache_basedirs_globs=${_kaarne_pd_glob_sources}\n"
        "violations=${_kaarne_pd_violation_count}\n"
        "uncached_targets=${_kaarne_pd_uncached}\n"
        "violation_detail=${_viol_oneline}\n")

    if(_kaarne_pd_violation_count GREATER 0)
        message(FATAL_ERROR
            "[KAARNE-PATH-DEFINE] ${_kaarne_pd_violation_count} compiled input(s) carry a worktree/build-root path:"
            "${_kaarne_pd_violations}\n"
            "kaarne's sccache basedirs normalisation strips such paths from the cache key, so this .obj would be "
            "served cross-worktree with ANOTHER worktree's path baked in (task 50faeb9b; doc 68 GI-2; "
            "task 7655591fa06d9170a94911fb7104adb5). Resolve the path at RUNTIME instead: relative to the running "
            "binary (GetModuleFileNameW) with a data file copied next to it, or from KAARNE_PROJECT_ROOT/"
            "KAARNE_REPO_ROOT. A genuinely unavoidable case on a target's OWN private definitions may be allowlisted "
            "with KAARNE_ALLOW_PATH_DEFINE + KAARNE_ALLOW_PATH_DEFINE_REASON (the target is then compiled uncached) -- "
            "see Cmake/KaarneNoPathDefines.cmake.")
    endif()
    message(STATUS "[KAARNE-PATH-DEFINE] guard passed: ${_kaarne_pd_targets_checked} targets, ${_kaarne_pd_defs_checked} definitions, ${_files_scanned} generated files checked; uncached (allowlisted): ${_kaarne_pd_uncached}")
endfunction()

# Registered from wherever this module is included (the top-level
# CMakeLists.txt, right after project()) -- runs once, after the rest of
# the top-level directory, so every subdirectory/dependency target exists.
if(CMAKE_VERSION VERSION_LESS 3.19)
    message(FATAL_ERROR "[KAARNE-PATH-DEFINE] this guard needs CMake >= 3.19 (cmake_language(DEFER)); running ${CMAKE_VERSION}")
endif()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL kaarne_enforce_no_path_defines)
