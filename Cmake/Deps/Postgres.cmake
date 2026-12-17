# SPDX-License-Identifier: AGPL-3.0-or-later
# Uses the OFFICIAL libpq headers at configure time, with libpq itself loaded at RUNTIME.
#
# Storage/PgDriver.cpp types its libpq function table as decltype(&PQxxx) from <libpq-fe.h> and reads
# the built-in type OIDs from <catalog/pg_type_d.h> -- no hand-declared ABI anywhere. Nothing links
# libpq (Platform::DynamicLibrary loads it on the first postgres open) and NOTHING here becomes a
# compile definition: the only effect is which Storage source is compiled and the include
# directories of that one source file.
#
# INPUT -- the consumer contract the build tool's recorded storage seam produces. The
# tool controls a job's ENVIRONMENT (the launcher runs `cmake --preset`), so the selection arrives as
# env vars on an EXPLICIT configure and is then PERSISTED in the cache:
#   Both env vars are read through Cmake/KaarneEnv.cmake: KAARNE_<X> only.
#   KAARNE_BUILD_STORAGE  "postgres" | "sqlite", set by the producer ONLY on a configure step.
#     postgres -> KAARNE_PG_ROOT (env, required non-empty) is stored in the cache var KAARNE_PG_ROOT and
#                 KAARNE_REQUIRE_POSTGRES is forced ON: missing headers fail the configure, never a
#                 silent unavailable driver.
#     sqlite   -> the cached KAARNE_PG_ROOT is cleared and KAARNE_REQUIRE_POSTGRES forced OFF.
#     UNSET    -> the cache is left exactly as the last explicit configure wrote it. This is what keeps
#                 an automatic re-configure inside a later build step (CONFIGURE_DEPENDS globs), whose
#                 job env carries neither var, from flipping the driver.
#     anything else -> configure error.
#   A manual/CI configure may instead pass -DKAARNE_PG_ROOT=<root> [-DKAARNE_REQUIRE_POSTGRES=ON]
#   directly (same cache vars). No default machine path, no default-path search.
#   Headers looked for under the root, first match wins:
#     libpq-fe.h            <root>/include              | <root>/include/postgresql
#     catalog/pg_type_d.h   <root>/include/server       | <root>/include/postgresql/server
#   (Linux distro layouts with a version directory, e.g. /usr/include/postgresql/16/server, are NOT
#   probed yet: give the root whose include/ holds both, or extend this list with a test.)
#   CONFIGURE LOG LINE (provenance for the producer, exactly one of):
#     -- kaarne: postgres driver BUILT -- libpq headers <dir>, type OIDs <dir> (libpq is loaded at runtime)
#     -- kaarne: postgres driver NOT built (<why>); a postgres open is refused as "not available in this build"
#
# OUTPUT (CMake variables only):
#   KAARNE_HAVE_LIBPQ_HEADERS     ON when both headers were found, else OFF
#   KAARNE_LIBPQ_INCLUDE_DIR      the directory holding libpq-fe.h (when ON)
#   KAARNE_PG_SERVER_INCLUDE_DIR  the directory holding catalog/pg_type_d.h (when ON)
# The storage target then compiles Storage/PgDriver.cpp (ON) or Storage/PgDriverUnavailable.cpp (OFF,
# every postgres open refused by name: "not available in this build").

include("${CMAKE_CURRENT_LIST_DIR}/../KaarneEnv.cmake")
set(KAARNE_PG_ROOT "" CACHE PATH "PostgreSQL installation root whose include/ has libpq-fe.h and server/catalog/pg_type_d.h (headers only; libpq is loaded at runtime)")
option(KAARNE_REQUIRE_POSTGRES "Fail configure when the libpq headers are not found under KAARNE_PG_ROOT" OFF)

kaarne_env(BUILD_STORAGE _kaarne_build_storage _kaarne_build_storage_defined)
if (_kaarne_build_storage_defined)
    if ("${_kaarne_build_storage}" STREQUAL "postgres")
        kaarne_env(PG_ROOT _kaarne_pg_env_root)
        if ("${_kaarne_pg_env_root}" STREQUAL "")
            message(FATAL_ERROR "kaarne: KAARNE_BUILD_STORAGE=postgres but the KAARNE_PG_ROOT environment variable is empty or unset")
        endif ()
        set(KAARNE_PG_ROOT "${_kaarne_pg_env_root}" CACHE PATH "PostgreSQL installation root (set by KAARNE_BUILD_STORAGE=postgres)" FORCE)
        set(KAARNE_REQUIRE_POSTGRES ON CACHE BOOL "Fail configure when the libpq headers are not found under KAARNE_PG_ROOT" FORCE)
    elseif ("${_kaarne_build_storage}" STREQUAL "sqlite")
        set(KAARNE_PG_ROOT "" CACHE PATH "PostgreSQL installation root (cleared by KAARNE_BUILD_STORAGE=sqlite)" FORCE)
        set(KAARNE_REQUIRE_POSTGRES OFF CACHE BOOL "Fail configure when the libpq headers are not found under KAARNE_PG_ROOT" FORCE)
    else ()
        message(FATAL_ERROR "kaarne: KAARNE_BUILD_STORAGE must be \"postgres\" or \"sqlite\", got \"${_kaarne_build_storage}\"")
    endif ()
endif ()

set(KAARNE_HAVE_LIBPQ_HEADERS OFF)
set(KAARNE_LIBPQ_INCLUDE_DIR "")
set(KAARNE_PG_SERVER_INCLUDE_DIR "")
set(_kaarne_pg_why "KAARNE_PG_ROOT is not set")
if (KAARNE_PG_ROOT)
    file(TO_CMAKE_PATH "${KAARNE_PG_ROOT}" _kaarne_pg_root)
    foreach (_dir "${_kaarne_pg_root}/include" "${_kaarne_pg_root}/include/postgresql")
        if (NOT KAARNE_LIBPQ_INCLUDE_DIR AND EXISTS "${_dir}/libpq-fe.h")
            set(KAARNE_LIBPQ_INCLUDE_DIR "${_dir}")
        endif ()
    endforeach ()
    foreach (_dir "${_kaarne_pg_root}/include/server" "${_kaarne_pg_root}/include/postgresql/server")
        if (NOT KAARNE_PG_SERVER_INCLUDE_DIR AND EXISTS "${_dir}/catalog/pg_type_d.h")
            set(KAARNE_PG_SERVER_INCLUDE_DIR "${_dir}")
        endif ()
    endforeach ()
    if (KAARNE_LIBPQ_INCLUDE_DIR AND KAARNE_PG_SERVER_INCLUDE_DIR)
        set(KAARNE_HAVE_LIBPQ_HEADERS ON)
    elseif (NOT KAARNE_LIBPQ_INCLUDE_DIR)
        set(_kaarne_pg_why "no libpq-fe.h under ${_kaarne_pg_root}/include")
    else ()
        set(_kaarne_pg_why "no catalog/pg_type_d.h under ${_kaarne_pg_root}/include/server")
    endif ()
endif ()

if (KAARNE_HAVE_LIBPQ_HEADERS)
    message(STATUS "kaarne: postgres driver BUILT -- libpq headers ${KAARNE_LIBPQ_INCLUDE_DIR}, type OIDs ${KAARNE_PG_SERVER_INCLUDE_DIR} (libpq is loaded at runtime)")
elseif (KAARNE_REQUIRE_POSTGRES)
    message(FATAL_ERROR "kaarne: KAARNE_REQUIRE_POSTGRES is ON but the postgres driver cannot be built: ${_kaarne_pg_why}")
else ()
    message(STATUS "kaarne: postgres driver NOT built (${_kaarne_pg_why}); a postgres open is refused as \"not available in this build\"")
endif ()
