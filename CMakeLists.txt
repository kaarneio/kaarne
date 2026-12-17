# SPDX-License-Identifier: AGPL-3.0-or-later
#####################################################################
#                                                                   #
#                              kaarne                                #
#                                                                   #
#####################################################################

cmake_minimum_required(VERSION 3.12...4.0)

# VERSION feeds the configured kaarne/Version.hpp (the
# /api/status "kaarne" version string — no version constant existed anywhere
# in the codebase before it). Pre-1.0, bumped by hand at meaningful
# milestones. The ONE version string: see KAARNE_VERSION_FULL below.
project(kaarne VERSION 1.4.0 LANGUAGES CXX C)

# Every option / CACHE name below carries the new spelling only. An old-spelled cache entry (a build folder
# configured before the rename) or an old -D is not read: such a configure behaves as if it were unset, so that folder is
# configured again with the new names. By path: CMAKE_MODULE_PATH is set further down.
include("${CMAKE_CURRENT_SOURCE_DIR}/Cmake/KaarneEnv.cmake")

# Pre-release label of a release build ("1.4.0-beta"; empty = a plain "1.4.0").
# scripts/package-release.* and scripts/check-version-tag.* PARSE the next two
# lines (the project() VERSION above and this default), so keep their shape.
set(KAARNE_VERSION_PRERELEASE "beta" CACHE STRING "Pre-release label appended to the version in a release build (empty for none).")
# OFF (the default): every local build is "<x.y.z>-dev". ON (release CI and
# scripts/package-release.*): "<x.y.z>-<KAARNE_VERSION_PRERELEASE>".
option(KAARNE_RELEASE_BUILD "Build as a release: version string without the -dev suffix." OFF)
if (KAARNE_RELEASE_BUILD)
    set(KAARNE_VERSION_IS_RELEASE true)
    if (KAARNE_VERSION_PRERELEASE)
        set(KAARNE_VERSION_FULL "${PROJECT_VERSION}-${KAARNE_VERSION_PRERELEASE}")
    else()
        set(KAARNE_VERSION_FULL "${PROJECT_VERSION}")
    endif()
else()
    set(KAARNE_VERSION_IS_RELEASE false)
    set(KAARNE_VERSION_FULL "${PROJECT_VERSION}-dev")
endif()

# The `debug`
# MCP tool (src/kaarne/Mcp/Tools/ToolsDebug.*, per-session in-memory test hooks
# such as test_storage). Default ON for every dev and CI build, OFF for a
# release build (KAARNE_RELEASE_BUILD=ON, which release.yml and
# scripts/package-release.* configure; they also pass OFF explicitly). OFF
# means ToolsDebug.cpp is not compiled, the Debug tool group is not
# registered (so `debug` is absent from tools/list), and every override
# lookup (ToolsBuild.cpp) is compiled out via the KAARNE_ENABLE_DEBUG_TOOLS=0
# definition below. A release configured with it ON is refused: that is the
# guard against shipping a debug-enabled build by mistake.
if (KAARNE_RELEASE_BUILD)
    set(_kaarne_debug_tools_default OFF)
else()
    set(_kaarne_debug_tools_default ON)
endif()
option(KAARNE_ENABLE_DEBUG_TOOLS "Compile in and register the debug-only `debug` MCP tool (dev/CI ON, release OFF)." ${_kaarne_debug_tools_default})

# The sanctioned way to configure the debug-tools-OFF (release
# shaped) variant through the build tool (`build action=configure|build|test`),
# which always runs the generated kaarne-build.* launcher with the same
# `cmake --preset ... -DENABLE_TESTING=ON` line and so can pass no -D of its
# own. The variant is named by EITHER the environment variable
# KAARNE_BUILD_VARIANT (read through Cmake/KaarneEnv.cmake) or a
# one-word file `kaarne-build-variant` in the build directory (CMAKE_BINARY_DIR;
# the file wins nothing over the variable, they must agree if both are set).
# The only variant is `debug-tools-off`: it forces
# KAARNE_ENABLE_DEBUG_TOOLS to OFF on every configure that sees it. With neither
# present the option takes its normal default again, also on a build directory
# that was last configured with the variant (the cache entry is then reset), so
# removing the file and reconfiguring is the way back. An unknown value is a
# configure error (a typo never silently configures the default ON build).
# docs/build-test-scopes.md section 11 ("Building and proving the OFF variant").
# Cmake/KaarneEnv.cmake is included at the top of this file.
kaarne_env(BUILD_VARIANT _kaarne_build_variant)
string(STRIP "${_kaarne_build_variant}" _kaarne_build_variant)
# The file is `kaarne-build-variant` (nothing in this repo writes it, a person does).
set(_kaarne_variant_path "${CMAKE_BINARY_DIR}/kaarne-build-variant")
if (EXISTS "${_kaarne_variant_path}")
    file(READ "${_kaarne_variant_path}" _kaarne_variant_file)
    string(STRIP "${_kaarne_variant_file}" _kaarne_variant_file)
    if (_kaarne_build_variant AND _kaarne_variant_file AND NOT _kaarne_build_variant STREQUAL _kaarne_variant_file)
        message(FATAL_ERROR "KAARNE_BUILD_VARIANT=\"${_kaarne_build_variant}\" disagrees with ${_kaarne_variant_path} (\"${_kaarne_variant_file}\") -- set one (task c7fd1d1d)")
    endif()
    if (NOT _kaarne_build_variant)
        set(_kaarne_build_variant "${_kaarne_variant_file}")
    endif()
endif()
if (NOT _kaarne_build_variant STREQUAL "" AND NOT _kaarne_build_variant STREQUAL "debug-tools-off")
    message(FATAL_ERROR "Unknown kaarne build variant \"${_kaarne_build_variant}\" (KAARNE_BUILD_VARIANT / kaarne-build-variant): the only variant is \"debug-tools-off\" (task c7fd1d1d)")
endif()
if (_kaarne_build_variant STREQUAL "debug-tools-off")
    set(KAARNE_ENABLE_DEBUG_TOOLS OFF CACHE BOOL "Compile in and register the debug-only `debug` MCP tool (dev/CI ON, release OFF)." FORCE)
    set(_KAARNE_DEBUG_TOOLS_FORCED_BY_VARIANT ON CACHE INTERNAL "KAARNE_ENABLE_DEBUG_TOOLS was forced OFF by the debug-tools-off build variant")
elseif (_KAARNE_DEBUG_TOOLS_FORCED_BY_VARIANT)
    # The variant was removed since the last configure: the forced OFF is not a deliberate choice, restore the default.
    set(KAARNE_ENABLE_DEBUG_TOOLS ${_kaarne_debug_tools_default} CACHE BOOL "Compile in and register the debug-only `debug` MCP tool (dev/CI ON, release OFF)." FORCE)
    unset(_KAARNE_DEBUG_TOOLS_FORCED_BY_VARIANT CACHE)
endif()
message(STATUS "kaarne build variant: ${_kaarne_build_variant} (KAARNE_ENABLE_DEBUG_TOOLS=${KAARNE_ENABLE_DEBUG_TOOLS})")
if (KAARNE_RELEASE_BUILD AND KAARNE_ENABLE_DEBUG_TOOLS)
    message(FATAL_ERROR "KAARNE_ENABLE_DEBUG_TOOLS=ON in a release build (KAARNE_RELEASE_BUILD=ON): a release never ships the debug tool -- configure with -DKAARNE_ENABLE_DEBUG_TOOLS=OFF (task 0421d929)")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# The MSVC runtime is linked statically, so a packaged binary needs no VC++
# redistributable, whose install takes admin rights (the install promises none). Without this every binary exits
# 0xC0000135 on a fresh Windows. Set here, before any dependency or target exists: each target, third-party ones
# included, takes its MSVC_RUNTIME_LIBRARY from this, and the test binaries too, so the gate runs the runtime that ships.
# (CMP0091 is NEW through the cmake_minimum_required range above.) scripts/verify-package.* fail a package that imports
# the runtime. Nothing here may load a DLL that shares CRT state with us: libpq, the only DLL loaded, has its own CRT
# and its memory goes back through PQfreemem/PQclear. Ignored by non-MSVC compilers.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# CMake defaults CXX_SCAN_FOR_MODULES ON for any C++20-and-up target under
# Ninja, which gives every translation unit here a "Scanning ... for CXX
# dependencies" step even though this project contains no C++ modules at
# all — a measurable tax on a full rebuild for zero benefit today.
# Flip back ON (per-target, not here globally: CMAKE_CXX_MODULE_STD/
# CXX_SCAN_FOR_MODULES as *global* settings can silently corrupt a C-only
# target) if/when kaarne actually adopts modules.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

#####################################################################
#?##################### Custom [Global] Sections #####################?#

option(ENABLE_WARNINGS "Enable warnings." ON)
option(ENABLE_WARNINGS_AS_ERRORS "Enable warnings as errors." OFF)

option(ENABLE_SANITIZE_ADDR "Enable AddressSanitizer." OFF)
option(ENABLE_SANITIZE_UNDEF "Enable UndefinedBehaviorSanitizer." OFF)

option(ENABLE_TESTING "Enable a Unit Testing build." OFF)

# Gates Threadix (Dependencies/Threadix) and any threaded call site that
# depends on it (e.g. concurrent embedding requests). Kept as a real CMake
# option rather than unconditionally on, so a minimal embedding-of-kaarne can
# still opt out.
option(KAARNE_ENABLE_THREADING "Enable Threadix-based concurrency (e.g. parallel embedding requests)." ON)

# The CORE/tiering vision is real target-inclusion options:
# a parse-only consumer (kaarne_parsing alone) no longer has to
# drag in sqlite/httplib just because they happened to live in the same
# monolithic library. Default ON — every existing consumer (kaarne_mcp,
# kaarne, kaarne_tests) still requires both today (Mcp/Server.hpp includes
# Storage:: types directly), so turning either OFF is a new capability this
# pass introduces the *option* for, not something every downstream target
# has been made to gracefully degrade without yet — that's still open work,
# tracked for whenever a real parse-only consumer (kaarne-index?) actually
# needs it.
option(KAARNE_ENABLE_STORAGE "Enable the Storage:: layer (SQLite-backed symbol/memory persistence)." ON)
option(KAARNE_ENABLE_EMBEDDINGS "Enable the Embedding:: layer (semantic search providers)." ON)

set(CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/Cmake)
include(Kaarne_CMake)
include(CPM)

# Configure FAILS if any compile definition / -D flag / configure_file'd
# source or header anywhere in this build (deps included) carries a
# worktree or build-root path -- kaarne's sccache basedirs normalisation
# strips such values from the cache key, so they get served cross-worktree.
# Registered here, runs deferred at the
# END of this file once every target exists. Rule, allowlist
# (KAARNE_ALLOW_PATH_DEFINE + _REASON) and the uncached-target exclusion
# mechanism are documented in the module itself.
include(KaarneNoPathDefines)

if(ENABLE_SANITIZE_ADDR OR ENABLE_SANITIZE_UNDEF)
    Add_Sanitizer_Flags()
endif()

#####################################################################
#?########################## Dependencies ##########################?#

# One file per dependency under Cmake/Deps/, each fetching
# its own package and exporting exactly one target (each file's own header
# comment carries the reasoning). Doctest.cmake/Threadix.cmake own their
# ENABLE_TESTING/KAARNE_ENABLE_THREADING gates internally so
# this root file includes all six unconditionally.
include(Deps/NlohmannJson)
include(Deps/TreeSitter)
include(Deps/Sqlite)
include(Deps/CppHttplib)
include(Deps/Doctest)
include(Deps/Threadix)
# libpq HEADERS only (KAARNE_PG_ROOT); libpq is runtime-loaded.
include(Deps/Postgres)

#####################################################################

# Sources and headers collected from active directories.
# Directories NOT listed here are NOT compiled.
# CMake re-configures automatically when files are added/removed (CONFIGURE_DEPENDS).
#
# Six per-domain targets instead of one
# kaarne_core monolith, each linking only the third-party deps its own
# sources actually touch (Verified per-directory #include audit). kaarne_core
# becomes a pure INTERFACE umbrella below, so every existing consumer
# (kaarne_mcp, tests) is untouched — this is a build-only change, zero
# source edits anywhere in src/.

FN_Collect_Sources(KAARNE_PARSING_SOURCES KAARNE_PARSING_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Parsing"
)
add_library(kaarne_parsing STATIC ${KAARNE_PARSING_SOURCES} ${KAARNE_PARSING_HEADERS})
target_include_directories(kaarne_parsing PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kaarne_parsing PUBLIC
    tree_sitter_runtime
    tree_sitter_cpp_grammar
    tree_sitter_gdscript_grammar
    tree_sitter_rust_grammar
    tree_sitter_typescript_grammar
    tree_sitter_tsx_grammar
    tree_sitter_java_grammar
    tree_sitter_markdown_grammar
)
Target_Set_Warnings(kaarne_parsing ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# Platform/ backend selection: one backend file per OS per interface
# (src/kaarne/Platform/README.md). win32/ on Windows, posix/ everywhere else.
if (WIN32)
    set(KAARNE_PLATFORM_BACKEND_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/win32")
else()
    set(KAARNE_PLATFORM_BACKEND_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/posix")
endif()
set(KAARNE_PLATFORM_BACKEND_SOURCES
    "${KAARNE_PLATFORM_BACKEND_DIR}/Paths.cpp"
    "${KAARNE_PLATFORM_BACKEND_DIR}/Process.cpp"
    "${KAARNE_PLATFORM_BACKEND_DIR}/Time.cpp"
    "${KAARNE_PLATFORM_BACKEND_DIR}/Signals.cpp"
    # Platform::ProcessTable -- identity, liveness, the identity-proven stop (both OSes).
    "${KAARNE_PLATFORM_BACKEND_DIR}/ProcessTable.cpp"
    # Raw append file, thread stacks, minidump, symbols (DbgHelp via #pragma comment).
    "${KAARNE_PLATFORM_BACKEND_DIR}/FreezeDump.cpp"
    # The server.log writer's append/lock/identity/rename file primitives.
    "${KAARNE_PLATFORM_BACKEND_DIR}/LogFile.cpp"
    # Platform::LocalPipe -- the agent host's same-user named pipe / unix socket.
    "${KAARNE_PLATFORM_BACKEND_DIR}/LocalPipe.cpp"
    # Platform::DetachedChild -- the daemon starts kaarne-agent-host through it.
    "${KAARNE_PLATFORM_BACKEND_DIR}/DetachedLaunch.cpp"
    # Platform::NamedText -- the daemon publishes its KAARNE_HOME per port.
    "${KAARNE_PLATFORM_BACKEND_DIR}/NamedText.cpp"
    # Platform::NetworkInfo -- the service list and adapter addresses remote-access detection reads.
    "${KAARNE_PLATFORM_BACKEND_DIR}/NetworkInfo.cpp"
    # Platform::UserFile -- the user-only temp file and the plain "open" of the WireGuard app.
    "${KAARNE_PLATFORM_BACKEND_DIR}/UserFile.cpp"
    # Platform::SystemInfo -- RAM total/available and the host name (the CPU count and the
    # nvidia-smi parser are portable: Platform/SystemInfo.cpp).
    "${KAARNE_PLATFORM_BACKEND_DIR}/SystemInfo.cpp"
    # Platform::stdin_is_terminal -- the download gate's `yes` is read from a terminal only.
    "${KAARNE_PLATFORM_BACKEND_DIR}/Terminal.cpp"
    # Platform::Environment -- the one startup env snapshot (win32 owns the Windows one that
    # Orchestrator::EnvironmentSnapshot forwards to), name semantics, child env allow-list construction.
    "${KAARNE_PLATFORM_BACKEND_DIR}/Environment.cpp"
    # Platform::Shell -- which generated build launcher the script host runs.
    "${KAARNE_PLATFORM_BACKEND_DIR}/Shell.cpp"
    # Platform::DynamicLibrary -- the PostgreSQL
    # driver loads libpq at runtime (win32 LoadLibraryExW / posix dlopen); a loaded library is never unloaded.
    "${KAARNE_PLATFORM_BACKEND_DIR}/DynamicLibrary.cpp"
    # Platform::Daemon -- the POSIX flock singleton and the setsid detached launch of the daemon
    # and the model host (win32: an honest no-op; DaemonControl keeps its named-object / CreateProcessW arm there).
    "${KAARNE_PLATFORM_BACKEND_DIR}/Daemon.cpp"
    # Platform::TreeWalk -- the folder census' disk-usage walk (never enters a reparse point).
    "${KAARNE_PLATFORM_BACKEND_DIR}/TreeWalk.cpp"
)
# Platform::ChildProcess is POSIX-only for now -- on Windows AgentProcess keeps its own
# CreateProcessW/job-object arm and nothing calls it there (Platform/README.md).
if (NOT WIN32)
    list(APPEND KAARNE_PLATFORM_BACKEND_SOURCES "${KAARNE_PLATFORM_BACKEND_DIR}/ChildProcess.cpp")
else()
    # The STARTUPINFOEXW + PROC_THREAD_ATTRIBUTE_HANDLE_LIST every inheriting
    # CreateProcessW site uses (win32/ChildStdio.hpp). Windows-only: POSIX spawns have no handle inheritance.
    list(APPEND KAARNE_PLATFORM_BACKEND_SOURCES "${KAARNE_PLATFORM_BACKEND_DIR}/ChildStdio.cpp")
endif()

FN_Collect_Sources(KAARNE_DISCOVERY_SOURCES KAARNE_DISCOVERY_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Discovery"
    EXTRA_SOURCES
        # Shared UTF-8/path conversion, used by GitDiscovery.cpp
        # and also by ProjectRoot.cpp
        # (which kaarne_mcp and kaarne-index both reach transitively via
        # kaarne_core -> this target) — compiled here since kaarne_discovery
        # is the first target in the link graph every consumer shares.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Utf8Path.cpp"
        # Moved out of kaarne::Mcp so kaarne-index
        # (kaarne_core only, never kaarne_mcp) can resolve the same database
        # path Server::create/AdminCli.cpp do.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ProjectRoot.cpp"
        # The .kaarne folder and database names of a root, for ProjectRoot.cpp and LogPath.cpp.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/HomeMigration.cpp"
        # The getenv_string helper — moved here from
        # kaarne_mcp for the same kaarne-index-reachability reason as the two
        # above (kaarne-index's own open_database() needs it too).
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Env.cpp"
        # The brand seam Env.cpp routes KAARNE_ reads through.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Brand.cpp"
        # The one shared server.log root resolver every write_*_log helper
        # (Storage, Orchestrator, main.cpp, Mcp) now calls — same
        # first-shared-target-in-the-link-graph reasoning as Env.cpp above.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/LogPath.cpp"
        # The one logger thread behind
        # LogPath.cpp's append_server_log_line (bounded queue, rotation, roll-up).
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/AsyncLog.cpp"
        # process-wide stop reason +
        # "stopped line written" once-flag shared by main.cpp's exit/crash
        # handlers and HttpServer.cpp's run_http (two different targets).
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ShutdownTrail.cpp"
        # truncate_utf8_safe, promoted out of
        # Mcp/Tools/ToolsOrchestrator.cpp (the CONFIRMED handoff() crash fix)
        # so every Mcp/Tools/*.cpp and ApiRoutes.cpp
        # truncation site can share one implementation — same
        # first-shared-target-in-the-link-graph reasoning as Utf8Path.cpp
        # above.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/TextUtils.cpp"
        # src/kaarne/Platform/: the
        # one place an OS may show (README.md there). Portable files plus
        # exactly one backend directory per OS, selected here. Compiled in
        # this first-shared target for the same reason as Env.cpp/LogPath.cpp
        # above: every consumer (kaarne_storage, kaarne_orchestrator, kaarne_mcp,
        # kaarne-index) reaches it through kaarne_discovery.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/CommandLine.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/Environment.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/PathRules.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/SystemInfo.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Platform/Time.cpp"
        ${KAARNE_PLATFORM_BACKEND_SOURCES}
        # Secret-file policy (warn, never refuse) -- portable, sits on Platform::Paths + LogPath.
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/SecretFiles.cpp"
)
add_library(kaarne_discovery STATIC ${KAARNE_DISCOVERY_SOURCES} ${KAARNE_DISCOVERY_HEADERS})
target_include_directories(kaarne_discovery PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
if (KAARNE_ENABLE_THREADING)
    # GitDiscovery.cpp checks the macro itself.
    target_link_libraries(kaarne_discovery PUBLIC threadix_core)
    target_compile_definitions(kaarne_discovery PUBLIC KAARNE_ENABLE_THREADING)
endif()
Target_Set_Warnings(kaarne_discovery ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

FN_Collect_Sources(KAARNE_TASKS_SOURCES KAARNE_TASKS_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Tasks"
)
add_library(kaarne_tasks STATIC ${KAARNE_TASKS_SOURCES} ${KAARNE_TASKS_HEADERS})
target_include_directories(kaarne_tasks PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
Target_Set_Warnings(kaarne_tasks ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# Promoted out of Tasks/ into its own module —
# ingest-upload session state, not a task, and the future home of a more
# general (principal-scoped, delegation-capable) session concept. Both
# kaarne_mcp and kaarne_indexing link it directly, independent of kaarne_tasks.
FN_Collect_Sources(KAARNE_SESSIONS_SOURCES KAARNE_SESSIONS_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Sessions"
)
add_library(kaarne_sessions STATIC ${KAARNE_SESSIONS_SOURCES} ${KAARNE_SESSIONS_HEADERS})
target_include_directories(kaarne_sessions PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
Target_Set_Warnings(kaarne_sessions ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# The Orchestrator sub-project's own
# module: AgentProcess (the process-spawn primitive everything else in the
# Runner Core stage builds on), AgentSessionRegistry, and
# ClaudeHarness/FollowUpQueue (the command-line-building and mid-turn
# queueing halves). kaarne_mcp links it
# via kaarne_core (Server.hpp's own AgentSessionRegistry member) — see that
# target's own comment below.
FN_Collect_Sources(KAARNE_ORCHESTRATOR_SOURCES KAARNE_ORCHESTRATOR_HEADERS
    DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Orchestrator"
        # BuildProfile schema + detector.
        # Added here (a second DIRS entry, source-list-only)
        # rather than a new add_library section:
        # BuildProfileDetector.cpp reuses Worktree.hpp's PUBLIC
        # cache_root()/build_root() directly (same target, plain
        # #include, no new link edge needed) and reaches Storage::Database
        # /RepoStore only by header (kaarne_core always links
        # kaarne_orchestrator and kaarne_storage together — see kaarne_core's
        # own comment below — so the final executable always has both
        # regardless of which target's object list a given .cpp sits in).
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/BuildProfile"
)
add_library(kaarne_orchestrator STATIC ${KAARNE_ORCHESTRATOR_SOURCES} ${KAARNE_ORCHESTRATOR_HEADERS})
target_include_directories(kaarne_orchestrator PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# PRIVATE: ClaudeHarness.cpp (encode_stream_json_user_message's own
# message-shape encoding) and FollowUpQueue.cpp (drain_text_only()'s own text-vs-image
# classifier, parsing an encoded stdin line back apart) are the translation
# units that touch nlohmann::json — never in a public header of this
# module, same "Verified #include" policy kaarne_providers/kaarne_embedding
# already follow for the same dependency. cpp_httplib:
# RegistryProxyClient.cpp is a
# plain httplib::Client, same PRIVATE-link policy as every other httplib.h
# consumer in this codebase (kaarne_embedding, kaarne_mcp) — never in a
# public header of this module either.
target_link_libraries(kaarne_orchestrator PRIVATE nlohmann_json::nlohmann_json cpp_httplib)
Target_Set_Warnings(kaarne_orchestrator ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# The agent host's pure,
# unit-testable units -- frames, spool, delimiter index, the host state machine and its thread runtime. Linked by
# the kaarne-agent-host executable and kaarne_tests (the daemon-side client links it too). It needs only
# Platform (kaarne_discovery: LocalPipe, CommandSpec); nlohmann::json stays PRIVATE (the launch-spec codec).
FN_Collect_Sources(KAARNE_AGENT_HOST_SOURCES KAARNE_AGENT_HOST_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/AgentHost"
)
add_library(kaarne_agent_host STATIC ${KAARNE_AGENT_HOST_SOURCES} ${KAARNE_AGENT_HOST_HEADERS})
target_include_directories(kaarne_agent_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kaarne_agent_host PUBLIC kaarne_discovery PRIVATE nlohmann_json::nlohmann_json)
Target_Set_Warnings(kaarne_agent_host ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
# The daemon-side client (Orchestrator/AgentHostClient.cpp) speaks the host frames
# and writes the host launch spec, so kaarne_orchestrator links the pure units.
target_link_libraries(kaarne_orchestrator PUBLIC kaarne_agent_host)

# AI Core: model/endpoint/token config plus
# an Ollama HTTP client, in their own module so future non-embedding
# consumers (wiki generation, the Orchestrator) can share
# them without dragging in kaarne_embedding's own Provider interface, which
# is a vector-search-specific concept they don't need. Unconditional (not
# gated by KAARNE_ENABLE_EMBEDDINGS) for the same reason kaarne_tasks/
# kaarne_sessions are — it's core, not embedding-specific, even though
# kaarne_embedding is its only real consumer today.
FN_Collect_Sources(KAARNE_PROVIDERS_SOURCES KAARNE_PROVIDERS_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Providers"
)
add_library(kaarne_providers STATIC ${KAARNE_PROVIDERS_SOURCES} ${KAARNE_PROVIDERS_HEADERS})
target_include_directories(kaarne_providers PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kaarne_providers PRIVATE
    kaarne_discovery # AiConfig.cpp's getenv_string (Env.hpp/.cpp live there)
    cpp_httplib     # OllamaClient.cpp only — never in a public header, same policy as kaarne_embedding below
    nlohmann_json::nlohmann_json
)
Target_Set_Warnings(kaarne_providers ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# The model host role --
# `kaarne model-host <detect|run|status|stop>` (ModelHost/Cli.hpp) and the
# top-level argv classifier main.cpp gates the daemon start on
# (ModelHost/TopLevelRoute.hpp). Globbed like every module here, so the
# supervisor, detect and process pieces add files without editing
# this file; the links below are the ones those pieces are planned to need
# (the process seam in kaarne_orchestrator, the Ollama/llama-server clients in
# kaarne_providers, Env/Platform in kaarne_discovery). Linked into the kaarne
# executable and kaarne_tests only -- not kaarne_core, so kaarne-index never
# carries it.
FN_Collect_Sources(KAARNE_MODEL_HOST_SOURCES KAARNE_MODEL_HOST_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ModelHost"
)
add_library(kaarne_model_host STATIC ${KAARNE_MODEL_HOST_SOURCES} ${KAARNE_MODEL_HOST_HEADERS})
target_include_directories(kaarne_model_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kaarne_model_host PRIVATE
    kaarne_orchestrator
    kaarne_providers
    kaarne_discovery
    nlohmann_json::nlohmann_json
    cpp_httplib     # ModelHostClient.cpp's control-channel calls (a .cpp only, same policy as kaarne_providers)
)
Target_Set_Warnings(kaarne_model_host ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# read-only WireGuard detection --
# `kaarne remote-access detect` (RemoteAccess/Detect.hpp) and GET /api/instance/remote-access
# (kaarne_mcp calls detect()). Globbed like every module here, so further files are added without
# editing this file. kaarne_mcp links it PRIVATE (a static dependency, carried to every
# executable that links kaarne_mcp).
FN_Collect_Sources(KAARNE_REMOTE_ACCESS_SOURCES KAARNE_REMOTE_ACCESS_HEADERS
    DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/RemoteAccess"
)
add_library(kaarne_remote_access STATIC ${KAARNE_REMOTE_ACCESS_SOURCES} ${KAARNE_REMOTE_ACCESS_HEADERS})
target_include_directories(kaarne_remote_access PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kaarne_remote_access PRIVATE
    kaarne_orchestrator # AgentProcess: the one `wg --version` child
    kaarne_discovery    # Env.hpp getenv_string
    nlohmann_json::nlohmann_json
)
Target_Set_Warnings(kaarne_remote_access ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

if (KAARNE_ENABLE_EMBEDDINGS)
    FN_Collect_Sources(KAARNE_EMBEDDING_SOURCES KAARNE_EMBEDDING_HEADERS
        DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Embedding"
    )
    add_library(kaarne_embedding STATIC ${KAARNE_EMBEDDING_SOURCES} ${KAARNE_EMBEDDING_HEADERS})
    target_include_directories(kaarne_embedding PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    # PUBLIC: OllamaProvider.hpp's own public header includes
    # Providers/OllamaClient.hpp (it holds one by value) — same
    # "Verified #include" reasoning kaarne_storage's PUBLIC links of
    # kaarne_parsing/kaarne_discovery already follow.
    target_link_libraries(kaarne_embedding PUBLIC kaarne_providers)
    # PRIVATE, not PUBLIC (a PUBLIC link would leak it) — only
    # Embedding/HttpProvider.cpp actually uses cpp_httplib, entirely within
    # its own .cpp file, so nothing outside kaarne_embedding needs it on its
    # include path.
    target_link_libraries(kaarne_embedding PRIVATE
        cpp_httplib
        nlohmann_json::nlohmann_json
    )
    Target_Set_Warnings(kaarne_embedding ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
endif()

if (KAARNE_ENABLE_STORAGE)
    FN_Collect_Sources(KAARNE_STORAGE_SOURCES KAARNE_STORAGE_HEADERS
        DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Storage"
        EXTRA_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Hash.cpp"
    )
    # Source SELECTION (Cmake/Deps/Postgres.cmake), never a
    # define -- the official-header driver when the libpq headers were found under KAARNE_PG_ROOT, else
    # the unavailable one. Only PgDriver.cpp sees the PostgreSQL include directories.
    set(_kaarne_pg_driver "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Storage/PgDriver.cpp")
    set(_kaarne_pg_unavailable "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Storage/PgDriverUnavailable.cpp")
    list(REMOVE_ITEM KAARNE_STORAGE_SOURCES "${_kaarne_pg_driver}" "${_kaarne_pg_unavailable}")
    if (KAARNE_HAVE_LIBPQ_HEADERS)
        list(APPEND KAARNE_STORAGE_SOURCES "${_kaarne_pg_driver}")
        set_source_files_properties("${_kaarne_pg_driver}" PROPERTIES
            INCLUDE_DIRECTORIES "${KAARNE_LIBPQ_INCLUDE_DIR};${KAARNE_PG_SERVER_INCLUDE_DIR}")
    else ()
        list(APPEND KAARNE_STORAGE_SOURCES "${_kaarne_pg_unavailable}")
    endif ()
    add_library(kaarne_storage STATIC ${KAARNE_STORAGE_SOURCES} ${KAARNE_STORAGE_HEADERS})
    target_include_directories(kaarne_storage PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(kaarne_storage PUBLIC
        sqlite3_amalgamation
        kaarne_parsing # SymbolStore.cpp's extraction call — Verified #include
        kaarne_discovery # Staleness.cpp's path_from_utf8 (Utf8Path.cpp lives there) — Verified #include
    )
    # ProviderStore.cpp's own last_probe_models JSON column
    # (an array serialized/parsed with nlohmann::json, entirely inside its
    # .cpp, never in ProviderStore.hpp's own interface) — PRIVATE, same
    # "only the .cpp needs it" discipline as kaarne_embedding's own
    # cpp_httplib/nlohmann_json link above.
    target_link_libraries(kaarne_storage PRIVATE nlohmann_json::nlohmann_json)
    # Storage/RemoteVectorStore.cpp's client for a
    # hosted vector API -- a .cpp only, never in a public header, same policy as
    # every other cpp_httplib link here.
    target_link_libraries(kaarne_storage PRIVATE cpp_httplib)
    if (KAARNE_ENABLE_THREADING)
        # Embeddings.hpp/.cpp are the one Storage:: pair that actually
        # includes the real Threadix/Core/Threadpool.h (Verified), not just
        # a forward-declared pointer.
        target_link_libraries(kaarne_storage PUBLIC threadix_core)
        target_compile_definitions(kaarne_storage PUBLIC KAARNE_ENABLE_THREADING)
    endif()
    # Storage/SymbolStore's extraction cache (extraction table) keys on
    # this — bump by hand whenever collect_symbols' own logic changes in a
    # way that would produce different symbols for the same input. The
    # grammar/runtime version macros travel with tree_sitter_runtime/
    # tree_sitter_cpp_grammar/tree_sitter_gdscript_grammar themselves now
    # (see Cmake/Deps/TreeSitter.cmake) and reach
    # here transitively via kaarne_parsing, so this is the one macro that
    # still needs a home of its own: it versions kaarne's own extractor, not
    # a dependency.
    target_compile_definitions(kaarne_storage PUBLIC
        KAARNE_EXTRACTOR_VERSION=13 # bumped: C++ template_declaration transparency landed — collect_symbols now unwraps template_declaration explicitly (a templated function/class/member now produces the same Symbol its non-template equivalent would, extent-spliced to include the "template <...>" preamble in text/signature). v12: Java's import_kinds landed (Symbol::import_targets populated on top-level container symbols from non-wildcard import_declaration text, a new 'imports' edge kind resolved with rung 3's bare-name fallback disabled) — its own bump. v11: Java's inherits_kinds landed (InheritsSpec extended with field_name/unwrap_kind). v10: Java's call_kinds/callable_kinds landed. v9: fixed the multi-declarator name-extraction gap (extract_names now fans a "multiple: true" name field out into one Symbol per declarator instead of silently keeping only the first) — an existing-C++-output change, landed alongside Java's baseline LanguageSpec.
    )
    Target_Set_Warnings(kaarne_storage ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
endif()

if (KAARNE_ENABLE_STORAGE AND KAARNE_ENABLE_EMBEDDINGS)
    # Structural requirement, not a preference: Indexing/DirectoryIndexJob.hpp
    # and RemoteIngestJob.hpp both include Storage:: types directly in their
    # own public headers, and both take an Embedding::Provider* member —
    # Indexing cannot compile with either layer off (Verified #include audit).
    FN_Collect_Sources(KAARNE_INDEXING_SOURCES KAARNE_INDEXING_HEADERS
        DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Indexing"
    )
    add_library(kaarne_indexing STATIC ${KAARNE_INDEXING_SOURCES} ${KAARNE_INDEXING_HEADERS})
    target_include_directories(kaarne_indexing PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(kaarne_indexing PUBLIC
        kaarne_storage
        kaarne_parsing
        kaarne_embedding
        kaarne_discovery
        kaarne_tasks
        kaarne_sessions # RemoteIngestJob.hpp's own public header includes Sessions::ManifestEntry/IngestSession
    )
    # IndexConfig.cpp parses/writes `.kaarne/index.json`
    # with nlohmann::json inside the .cpp only — PRIVATE, same discipline as
    # kaarne_storage's own nlohmann_json link above.
    target_link_libraries(kaarne_indexing PRIVATE nlohmann_json::nlohmann_json)
    Target_Set_Warnings(kaarne_indexing ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
endif()

# The umbrella: INTERFACE-only (no sources of its own), so every existing
# consumer that links kaarne_core keeps working unmodified regardless of how
# many of the per-domain targets above actually got built.
add_library(kaarne_core INTERFACE)
target_link_libraries(kaarne_core INTERFACE
    kaarne_parsing
    kaarne_discovery
    kaarne_tasks
    kaarne_sessions
    kaarne_providers
    # Server.hpp now includes
    # kaarne/Orchestrator/AgentSessionRegistry.hpp directly (the SSE relay's
    # own session lookup), the same "a public header of a kaarne_core
    # consumer reaches into this module" reason kaarne_sessions is listed
    # here — added unconditionally, not gated by KAARNE_ENABLE_STORAGE/
    # _EMBEDDINGS, since AgentSessionRegistry itself has no Storage
    # dependency at all (see its own header comment).
    kaarne_orchestrator
)
if (KAARNE_ENABLE_EMBEDDINGS)
    target_link_libraries(kaarne_core INTERFACE kaarne_embedding)
endif()
if (KAARNE_ENABLE_STORAGE)
    target_link_libraries(kaarne_core INTERFACE kaarne_storage)
    # kaarne_storage and kaarne_orchestrator are mutually dependent static
    # libraries: Storage calls Orchestrator's HarnessRegistry
    # (normalize_harness_key, harness_has_capability, ...) and
    # ProcessSupervisor (kill_descendant_tree), and Orchestrator calls
    # Storage's ToolResultDeliveryStore (begin/accept_tool_result_delivery).
    # MSVC's linker resolves across every library; GNU ld makes one pass over
    # the archives in order and leaves whichever direction comes second
    # undefined (kaarne, kaarne-index, kaarne-agent-host on Linux).
    # Declaring both edges makes
    # the cycle known to CMake, which then repeats the pair on the link line
    # (its documented handling of cyclic STATIC libraries). $<LINK_ONLY:...>
    # keeps it a pure link edge: no include dirs or compile definitions
    # propagate across it, so no translation unit compiles differently.
    target_link_libraries(kaarne_storage INTERFACE $<LINK_ONLY:kaarne_orchestrator>)
    target_link_libraries(kaarne_orchestrator INTERFACE $<LINK_ONLY:kaarne_storage>)
endif()
if (KAARNE_ENABLE_STORAGE AND KAARNE_ENABLE_EMBEDDINGS)
    target_link_libraries(kaarne_core INTERFACE kaarne_indexing)
    # Storage/Embeddings.cpp calls Embedding::vector_to_blob (kaarne_embedding),
    # so kaarne_storage must declare that dependency itself. kaarne_core lists
    # kaarne_embedding BEFORE kaarne_storage (above); MSVC's linker resolves
    # across all libraries, but GNU ld makes one pass over the archives in
    # order and would leave vector_to_blob undefined.
    target_link_libraries(kaarne_storage PUBLIC kaarne_embedding)
endif()

FN_Collect_Sources(KAARNE_MCP_SOURCES KAARNE_MCP_HEADERS
    DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Mcp"
)
# The debug tool's sources only exist in a debug-tools build.
if (NOT KAARNE_ENABLE_DEBUG_TOOLS)
    list(FILTER KAARNE_MCP_SOURCES EXCLUDE REGEX "/Mcp/Tools/ToolsDebug\\.cpp$")
    list(FILTER KAARNE_MCP_HEADERS EXCLUDE REGEX "/Mcp/Tools/ToolsDebug\\.hpp$")
endif()

# The tool-group manifest, generated instead of
# hand-written or self-registering — see Tools/Registry.hpp's own comment
# for why. Each entry here becomes one #include of that group's header and
# one register_<group>_tools(tools) call in the generated Registry.cpp;
# adding/removing an entry is the entire mechanism for composing which
# tools ship in a given build, no source edits required. Order here is
# tools/list's order.
set(KAARNE_TOOL_GROUPS Core Index Search Memory Work Journal Git Build Permission Orchestrator)
# `debug` (last in tools/list) only when KAARNE_ENABLE_DEBUG_TOOLS.
if (KAARNE_ENABLE_DEBUG_TOOLS)
    list(APPEND KAARNE_TOOL_GROUPS Debug)
endif()

set(KAARNE_TOOL_GROUP_INCLUDES "")
set(KAARNE_TOOL_GROUP_CALLS "")
foreach(_kaarne_tool_group ${KAARNE_TOOL_GROUPS})
    string(APPEND KAARNE_TOOL_GROUP_INCLUDES "#include \"kaarne/Mcp/Tools/Tools${_kaarne_tool_group}.hpp\"\n")
    string(TOLOWER "${_kaarne_tool_group}" _kaarne_tool_group_lower)
    string(APPEND KAARNE_TOOL_GROUP_CALLS "        register_${_kaarne_tool_group_lower}_tools(tools);\n")
endforeach()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Mcp/Tools/Registry.cpp.in"
    "${CMAKE_BINARY_DIR}/generated/kaarne/Mcp/Tools/Registry.cpp"
    @ONLY
)

# The one version constant in the codebase, configured
# from project()'s VERSION — /api/status reports it. Generated into the
# same generated/ tree as Registry.cpp; kaarne_mcp's PUBLIC include dir
# below is what makes `#include "kaarne/Version.hpp"` resolve.
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Version.hpp.in"
    "${CMAKE_BINARY_DIR}/generated/kaarne/Version.hpp"
    @ONLY
)

# build identity (git
# short sha, dirty flag, fixed-per-identity build time) for ping / GET
# /api/version / GET /api/status / `kaarne --version`. Generated by
# Cmake/KaarneGenBuildInfo.cmake into a header ONLY src/kaarne/Mcp/BuildInfo.cpp
# includes, rewritten only when the identity changes -- so a new commit
# recompiles that one TU (plus relink), never the tree. Run once now (so the
# header exists for IDE/clangd after configure) and by an always-run target on
# every build; Ninja restat keeps an unchanged header from dirtying anything.
# No path-valued compile definitions: the script gets the source dir as a
# script argument, and the header holds only sha/flag/time strings.
set(KAARNE_BUILD_INFO_HEADER "${CMAKE_BINARY_DIR}/generated/kaarne/BuildInfoGenerated.hpp")
set(KAARNE_BUILD_INFO_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/Cmake/KaarneGenBuildInfo.cmake")
execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DKAARNE_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}" "-DKAARNE_OUT=${KAARNE_BUILD_INFO_HEADER}"
            -P "${KAARNE_BUILD_INFO_SCRIPT}"
    RESULT_VARIABLE _kaarne_build_info_rc)
if(NOT _kaarne_build_info_rc EQUAL 0)
    message(FATAL_ERROR "KaarneGenBuildInfo failed at configure (rc=${_kaarne_build_info_rc})")
endif()
add_custom_target(kaarne_build_info
    COMMAND "${CMAKE_COMMAND}" "-DKAARNE_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}" "-DKAARNE_OUT=${KAARNE_BUILD_INFO_HEADER}"
            -P "${KAARNE_BUILD_INFO_SCRIPT}"
    BYPRODUCTS "${KAARNE_BUILD_INFO_HEADER}"
    COMMENT "Refreshing build identity header"
    VERBATIM)

# The <kaarne>...</kaarne>
# CLAUDE.md section is binary-emitted from ONE authored template
# (ClaudeMdSectionTemplate.cpp.in), same configure_file-at-build-time
# machinery as Registry.cpp.in above — so the installed section can never
# drift from a hand-pasted copy in a script or tarball README. Bump this
# whenever the template's content changes meaningfully; it lands in the
# block's own "kaarne-section-version: N" marker line for future
# [VERSION_NOTICE]-style staleness detection. 11: the marker
# became <kaarne>...</kaarne> / kaarne-section-version; readers accept both.
# 12: the clause promising that the old branch prefix is still
# recognised left the template.
set(KAARNE_CLAUDEMD_SECTION_VERSION 12)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ClaudeMdSectionTemplate.cpp.in"
    "${CMAKE_BINARY_DIR}/generated/kaarne/ClaudeMdSectionTemplate.cpp"
    @ONLY
)

# kaarne_mcp (Mcp/ alone — the JSON-RPC transport, dispatch, and Server) is
# the only thing that knows what MCP is, kept as its own static library.
# Requires KAARNE_ENABLE_STORAGE/_EMBEDDINGS both ON today (Server.hpp
# includes Storage:: types directly) — not yet made to build without them;
# see the option comments above.
add_library(kaarne_mcp STATIC ${KAARNE_MCP_SOURCES} ${KAARNE_MCP_HEADERS} "${CMAKE_BINARY_DIR}/generated/kaarne/Mcp/Tools/Registry.cpp")
add_dependencies(kaarne_mcp kaarne_build_info)

# ApiRoutes.cpp
# (already this codebase's single largest translation unit, every /api/*
# route handler in one file by design) sits at MSVC's COFF object-format
# section-count limit, so more routes + helpers push it over (`fatal error C1128:
# number of sections exceeded object file format limit`) — not a code
# defect, the file is at the edge; Microsoft's own documented fix
# for C1128 is `/bigobj`, scoped to just this one file (not the whole
# kaarne_mcp target) to keep the blast radius of a build-only compiler-flag
# change as small as possible.
if(MSVC)
    # A Release build (/O2 /Ob2) inlines
    # enough into src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp to hit the same
    # C1128 on its own (Debug /Ob0 /Od does not), and the per-file list below
    # chases one translation unit at a time. /bigobj is a pure object-format
    # switch (no codegen or behaviour change), so the whole MCP library takes it.
    target_compile_options(kaarne_mcp PRIVATE /bigobj)
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Mcp/ApiRoutes.cpp"
        PROPERTIES COMPILE_OPTIONS "/bigobj"
    )
    # tests/api_routes_test.cpp (the route tests' single
    # translation unit) is at the same C1128 limit -- one more hermetic
    # route case does not fit even written without helper lambdas. Same
    # file-scoped fix, same reasoning.
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/api_routes_test.cpp"
        PROPERTIES COMPILE_OPTIONS "/bigobj"
    )
    # tests/orchestrator_tool_test.cpp
    # (a very large translation unit) crosses C1128 with the
    # `* KAARNE_QUICK` tag on its quick cases (tests/support/quick_tag.hpp). Same file-scoped fix.
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/orchestrator_tool_test.cpp"
        PROPERTIES COMPILE_OPTIONS "/bigobj"
    )
endif()

target_link_libraries(kaarne_mcp PUBLIC
    kaarne_core
    nlohmann_json::nlohmann_json
)
# Always defined (0 or 1) and PUBLIC, so every translation unit
# that sees ToolDeps/Server (kaarne_mcp, kaarne, kaarne_tests) agrees on it and
# `#if KAARNE_ENABLE_DEBUG_TOOLS` is well-defined everywhere. The old macro
# spelling is not defined any more.
if (KAARNE_ENABLE_DEBUG_TOOLS)
    target_compile_definitions(kaarne_mcp PUBLIC KAARNE_ENABLE_DEBUG_TOOLS=1)
else()
    target_compile_definitions(kaarne_mcp PUBLIC KAARNE_ENABLE_DEBUG_TOOLS=0)
endif()
# The configured kaarne/Version.hpp (see the configure_file above). PUBLIC so
# kaarne_tests can assert on the same constant /api/status serves.
target_include_directories(kaarne_mcp PUBLIC "${CMAKE_BINARY_DIR}/generated")
# HttpServer.cpp includes <httplib.h> directly, in a .cpp file only — PRIVATE
# is enough. Not inherited from kaarne_embedding's own (PRIVATE)
# link: that link doesn't propagate past kaarne_embedding,
# on purpose, so kaarne_mcp needs its own.
target_link_libraries(kaarne_mcp PRIVATE cpp_httplib)
# ApiRoutes.cpp calls RemoteAccess::detect (GET /api/instance/remote-access).
target_link_libraries(kaarne_mcp PRIVATE kaarne_remote_access)

# Make the httplib worker-pool size an explicit,
# documented decision instead of an implicit vendored default -- same
# "explicit rather than relying on httplib's own defaults" posture
# HttpServer.cpp's own set_payload_max_length/set_read_timeout comment
# already states for the OTHER two "load-bearing defaults". The vendored 0.51.0 ThreadPool (httplib.h ~:1568) exposes no
# occupancy introspection (jobs_/threads_ are private, no getter), so the
# hang watchdog's own "http-pool STILL-SATURATED" line can't ask httplib
# "how many workers are busy"; HttpServer.cpp instruments request entry/
# exit itself instead and compares it against THIS number, kept in exact
# sync with Storage::http_thread_pool_total() (LockTrace.hpp) by using the
# identical formula in both places -- max(8, hardware_concurrency()), no
# "-1" fudge the vendored default applies.
target_compile_definitions(kaarne_mcp PRIVATE
    "CPPHTTPLIB_THREAD_POOL_COUNT=((std::max)(8u,std::thread::hardware_concurrency()))"
)

Target_Set_Warnings(kaarne_mcp ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# The top-level command line (CLIHandler, the command
# table, the dispatcher and one handler file per command group). Exe-only
# like AdminCli.cpp, and compiled into kaarne_tests for tests/cli_handler_test.cpp.
set(KAARNE_CLI_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/AdminHandlers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/AdminPrincipal.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/AdoptBuildFolders.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/ConfigHandlers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/DaemonHandlers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/DesktopHandlers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Desktop/Launcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/Dispatcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Cli/ToolHandlers.cpp"
)

# AdminCli.cpp is exe-only — the five offline admin
# subcommands are a main()-adjacent concern, not part of the reusable
# kaarne_mcp library, so it's added directly here rather than into kaarne_mcp.
# ClaudeMdSection.cpp/(generated)ClaudeMdSectionTemplate.cpp, KaarneInitMcpJson.cpp,
# and SetupWizard.cpp join it for the same reason: `kaarne setup`/
# `kaarne claudemd` are main()-adjacent CLI concerns, not reusable MCP-server
# library code, and SetupWizard.cpp's live GET /api/me probe needs
# httplib::Client (kaarne_mcp's own PRIVATE cpp_httplib link doesn't reach
# here, same as KaarneIndexRemote.cpp's own reasoning — see this file's
# kaarne_tests block below for the include path that makes <httplib.h>
# resolve).
add_executable(kaarne
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/AdminCli.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/DaemonControl.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ClaudeMdSection.cpp"
    "${CMAKE_BINARY_DIR}/generated/kaarne/ClaudeMdSectionTemplate.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitMcpJson.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitHooks.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/SetupWizard.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Doctor.cpp"
    ${KAARNE_CLI_SOURCES}
)
target_link_libraries(kaarne PRIVATE kaarne_mcp kaarne_model_host kaarne_remote_access cpp_httplib)
Target_Set_Warnings(kaarne ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

# kaarne-index links kaarne_core ONLY — never
# kaarne_mcp — a build-enforced guarantee the CLI never grows MCP
# awareness (it drives the ingest HTTP wire as a plain REST/JSON client,
# same as any other future consumer of that wire would, not via kaarne's
# own MCP protocol types). nlohmann_json/cpp_httplib are its own direct
# PRIVATE links for exactly that reason: kaarne_core doesn't expose either
# transitively (both are PRIVATE inside kaarne_embedding/kaarne_mcp today).
add_executable(kaarne-index
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneIndex.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneIndexRemote.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitHooks.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitMcpJson.cpp"
)
target_link_libraries(kaarne-index PRIVATE
    kaarne_core
    nlohmann_json::nlohmann_json
    cpp_httplib
)
Target_Set_Warnings(kaarne-index ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
# `--version` prints kaarne::kVersion (the configured kaarne/Version.hpp), which this target does not
# reach through kaarne_core.
target_include_directories(kaarne-index PRIVATE "${CMAKE_BINARY_DIR}/generated")

# The tiny, disposable, its-own-binary helper
# AgentProcess::interrupt() spawns on Windows — see
# KaarneInterruptHelper.cpp's own header comment for the console-attachment
# dance it performs. No library links at all: pure Win32 API + libc, kept
# that way deliberately so this binary stays as small/fast-to-spawn as
# possible (it's spawned fresh on every interrupt, unlike every other
# executable target here).
add_executable(kaarne-interrupt-helper
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInterruptHelper.cpp"
)
Target_Set_Warnings(kaarne-interrupt-helper ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
# Only the generated, header-only kaarne/Version.hpp (a constexpr string); still no library link.
target_include_directories(kaarne-interrupt-helper PRIVATE "${CMAKE_BINARY_DIR}/generated")

# kaarne-agent-host:
# one per agent session -- owns the harness child (spawned through Orchestrator::AgentProcess, hence
# kaarne_core), spools its stdout and serves it over a same-user local pipe. Its own image name on purpose (the
# deploy script's path-scoped daemon stop and the kill guard never match it by name). Built beside kaarne.exe.
add_executable(kaarne-agent-host
    "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneAgentHost.cpp"
)
target_link_libraries(kaarne-agent-host PRIVATE kaarne_agent_host kaarne_core)
Target_Set_Warnings(kaarne-agent-host ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
# `--version` prints kaarne::kVersion (the configured kaarne/Version.hpp).
target_include_directories(kaarne-agent-host PRIVATE "${CMAKE_BINARY_DIR}/generated")

# One name per binary. The old spellings (an old-named hard link, an old-named agent-host phony target and
# old-prefixed library aliases) are gone; nothing in this build makes or answers to an old name.
# kaarne-index and kaarne-interrupt-helper no longer leave an old-named file beside them, and the old
# target names are gone.

if (ENABLE_TESTING)
    enable_testing()

    file(GLOB_RECURSE KAARNE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")

    # tests/main_known_flaky.cpp is the known_flaky_kaarne_tests target's own
    # entrypoint (below) — a second main() alongside tests/main.cpp's, so it
    # must come out of the shared glob before kaarne_tests links against it,
    # the same way that target later removes tests/main.cpp from its own copy
    # of this list.
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/main_known_flaky.cpp")

    # tests/fixtures/FakeClaudeHarness.cpp is its own
    # standalone executable (own main(), below) picked up by the recursive
    # glob above like any other tests/*.cpp file; removed here the same way
    # main_known_flaky.cpp is, so kaarne_tests doesn't try to link two
    # main()s.
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeClaudeHarness.cpp")

    # Same reason: tests/fixtures/
    # FakeCodexAppServer.cpp is the standalone kaarne-fake-codex-app-server
    # executable (own main(), below).
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeCodexAppServer.cpp")

    # Same reason:
    # tests/fixtures/FakeSccacheFork.cpp is its own standalone executable
    # (own main(), below), removed from kaarne_tests' own source list for
    # the identical "don't link two main()s" reason as FakeClaudeHarness.cpp
    # above.
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeSccacheFork.cpp")

    # Same reason: tests/fixtures/SelfSleepStandin.cpp is its own
    # standalone executable (own main(), below) too, removed from
    # kaarne_tests' own source list for the identical "don't link two
    # main()s" reason as FakeClaudeHarness.cpp/FakeSccacheFork.cpp above.
    # (CtrlCTrampoline.cpp doesn't need this: its entry point is wmain(),
    # not main(), so it never collides with tests/main.cpp's own main() in
    # the first place.)
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/SelfSleepStandin.cpp")
    # The fake daemon
    # daemon_control_test.cpp restarts -- its own executable (target below).
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeDaemonStandin.cpp")
    # The agent host's stub child / launcher -- its own executable (target below).
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/AgentHostStub.cpp")
    # The numbered-frame harness stand-in -- its own executable (target below).
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/SeqEmitter.cpp")
    # The TLS-exit-after-CRT-teardown child -- its own exe (kaarne-test-tls-exit), never part of the tests.
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/TlsExitAfterCrtTeardown.cpp")
    # The abort-without-dialog child -- its own exe (kaarne-test-abort-child).
    list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/AbortNoDialogChild.cpp")

    # CtrlCTrampoline.cpp is Windows-only (includes Windows.h, wmain entry
    # point; its own executable target is `if (WIN32)` below), so the test
    # glob must not pull it into kaarne_tests on other platforms.
    if (NOT WIN32)
        list(REMOVE_ITEM KAARNE_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/CtrlCTrampoline.cpp")
    endif()

    # kaarne-index's remote-mode logic (KaarneIndexRemote.cpp) lives outside
    # tests/ (it's real product code, shipped in the kaarne-index binary),
    # so the tests/*.cpp glob above doesn't pick it up on its own — added
    # explicitly so tests/kaarne_index_remote_test.cpp can call
    # kaarne::run_remote_index directly against a real in-process server,
    # the same way ingest_test.cpp exercises the wire it drives.
    # AdminCli.cpp similarly: the restore test calls
    # kaarne::backup_database directly against an injected temp Database.
    # KaarneInitHooks.cpp similarly again:
    # kaarne_index_init_hooks_test.cpp calls kaarne::write_claude_settings_hooks
    # directly against a real temp settings.json file. The setup wizard's
    # ClaudeMdSection.cpp/(generated)ClaudeMdSectionTemplate.cpp,
    # KaarneInitMcpJson.cpp, and SetupWizard.cpp join the same way — their
    # own test files call each's free functions directly.
    add_executable(kaarne_tests ${KAARNE_TEST_SOURCES}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneIndexRemote.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/AdminCli.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/DaemonControl.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitHooks.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ClaudeMdSection.cpp"
        "${CMAKE_BINARY_DIR}/generated/kaarne/ClaudeMdSectionTemplate.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitMcpJson.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/SetupWizard.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Doctor.cpp"
        ${KAARNE_CLI_SOURCES}
    )
    # cpp_httplib PRIVATE directly: several test files (http_transport_test.cpp,
    # ingest_test.cpp) include <httplib.h> themselves to drive a real
    # httplib::Client against run_http — not inherited from kaarne_mcp, whose
    # own link to cpp_httplib is PRIVATE for the same leak-avoidance
    # reason kaarne_embedding's is.
    target_link_libraries(kaarne_tests PRIVATE kaarne_mcp kaarne_orchestrator kaarne_model_host kaarne_remote_access kaarne_agent_host doctest cpp_httplib)
    # Same reasoning as kaarne_mcp's /bigobj
    # above -- a Release build (/O2 /Ob2) pushed tests/tools_build_test.cpp
    # past C1128 (Debug /Ob0 /Od does not), and the per-file list chases one
    # translation unit at a time. Object-format switch only, no codegen change.
    if(MSVC)
        target_compile_options(kaarne_tests PRIVATE /bigobj)
    endif()
    # guard_git_script_test.cpp shells out to the REAL, tracked
    # packaging/hooks/kaarne-guard-git.sh (never a test-local copy of its
    # logic -- a duplicated copy could silently drift from what actually
    # ships) and needs to find it on disk at runtime.
    #
    # Never `target_compile_definitions(kaarne_tests PRIVATE KAARNE_REPO_SOURCE_DIR=
    # "${CMAKE_CURRENT_SOURCE_DIR}")`: that bakes a per-worktree absolute path
    # into guard_git_script_test.cpp.obj at compile time. kaarne's own
    # SCCACHE_BASEDIRS (C:/work/proj/worktrees/*/*;C:/work/proj/build/*/*, see
    # src/kaarne/Orchestrator/Worktree.cpp, glob source in
    # the same file) strips ANY compiler-argument value that LOOKS like a
    # worktree/build-root path out of the MSVC preprocessed-text hash key
    # (MSVC has no direct mode -- Worktree.cpp), so ordinary TUs
    # stay cache-shareable across worktrees -- but that collaterally makes
    # THIS unchanged TU's .obj hash-identical across worktrees despite
    # embedding DIFFERENT KAARNE_REPO_SOURCE_DIR values. Whichever worktree
    # compiles it first silently "owns" the shared cache entry; every
    # other worktree gets a cache HIT linking in the FIRST worktree's
    # literal (and, once that worktree is deleted, dead) path --
    # exit_code 127 on every case in the file, reproducible in some
    # worktrees and not others on the exact same commit.
    #
    # Fix: no compile-time absolute path for this file, full stop. Copy
    # the real script to sit next to kaarne_tests.exe at BUILD time instead
    # (a plain filesystem copy -- invisible to the compiler's own cache
    # key) and resolve it at RUNTIME relative to the running test binary's
    # own location (GetModuleFileNameW), the exact same sibling-fixture
    # convention kaarne-fake-claude-harness.exe/kaarne-fake-sccache-fork.exe
    # already use below. copy_if_different keeps a stale copy from
    # lingering if the script's own content ever changes without
    # guard_git_script_test.cpp itself needing a rebuild.
    #
    # WARNING for whoever edits this file next: ANY new
    # target_compile_definitions()/add_definitions() whose VALUE is a path
    # under a worktree or build root (KAARNE_*_DIR, *_SOURCE_DIR,
    # *_BINARY_DIR, or anything CMAKE_CURRENT_SOURCE_DIR/CMAKE_BINARY_DIR-
    # derived) reintroduces this EXACT hazard -- SCCACHE_BASEDIRS strips it
    # from the cache key regardless of which target or file it's on, and
    # the breakage only shows up as an unrelated-looking failure in
    # SOME worktrees, not others, long after the define was added. Resolve
    # such paths at runtime instead (argv[0]/GetModuleFileNameW-relative,
    # or a build-time file copy like this one).
    #
    # This warning is ENFORCED, not just advisory -- Cmake/KaarneNoPathDefines.cmake
    # (included near the top of this file) fails configure on any such value, on any
    # target, dependency, directory, flag or generated source/header.
    #
    # The hooks have one file name, kaarne-*; the
    # old-named forwarders are gone.
    add_custom_command(TARGET kaarne_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/hooks/kaarne-guard-git.sh"
            "$<TARGET_FILE_DIR:kaarne_tests>"
        COMMENT "Copying kaarne-guard-git.sh next to kaarne_tests.exe (task 50faeb9b -- runtime-resolved sibling file, never a compile-time baked path)"
    )
    # tests/guard_kill_script_test.cpp
    # drives the REAL kill-guard wrappers and their shared analyzer, same
    # runtime-resolved sibling-file convention as kaarne-guard-git.sh above
    # (the wrappers find kaarne-guard-kill.py next to themselves).
    add_custom_command(TARGET kaarne_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/hooks/kaarne-guard-kill.sh"
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/hooks/kaarne-guard-kill.ps1"
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/hooks/kaarne-guard-kill.py"
            "$<TARGET_FILE_DIR:kaarne_tests>"
        COMMENT "Copying the kaarne-guard-kill hook (sh/ps1/py) next to kaarne_tests.exe (task 5ffb305e)"
    )
    # tests/transcript_golden_test.cpp reads the
    # recorded transcripts and their golden projections next to the binary,
    # same runtime-resolved sibling-file convention as the hooks above. A
    # target that always runs, not POST_BUILD: a fixture or golden edit with
    # no code change must still reach the binary's directory.
    add_custom_target(kaarne_tests_transcript_fixtures ALL
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/transcripts"
            "$<TARGET_FILE_DIR:kaarne_tests>/transcript-fixtures"
        COMMENT "Copying tests/fixtures/transcripts next to kaarne_tests.exe (task 66419701 transcript goldens)"
    )
    add_dependencies(kaarne_tests kaarne_tests_transcript_fixtures)

    # The model-store fixtures (hand-built GGUF headers + an Ollama-layout store with
    # 16-byte blobs, tests/fixtures/gguf and tests/fixtures/store) are read next to the binary, same convention and same
    # always-runs target as the transcripts above. The tests copy the store into a TempDir before mutating anything.
    add_custom_target(kaarne_tests_model_host_fixtures ALL
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gguf"
            "$<TARGET_FILE_DIR:kaarne_tests>/model-host-fixtures/gguf"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/store"
            "$<TARGET_FILE_DIR:kaarne_tests>/model-host-fixtures/store"
        COMMENT "Copying tests/fixtures/{gguf,store} next to kaarne_tests.exe (plan 77-M S-1 model store fixtures)"
    )
    add_dependencies(kaarne_tests kaarne_tests_model_host_fixtures)

    # The PowerShell
    # twin too -- guard_git_script_test.cpp now runs every gate-attestation
    # case through BOTH scripts so they can't drift apart. Same build-time
    # file copy, same "never a compile-time path" reasoning as the .sh above.
    add_custom_command(TARGET kaarne_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/hooks/kaarne-guard-git.ps1"
            "$<TARGET_FILE_DIR:kaarne_tests>"
        COMMENT "Copying kaarne-guard-git.ps1 next to kaarne_tests.exe (REPORT-GATE-4 -- both hook twins are tested)"
    )

    # tests/path_define_guard_test.cpp
    # drives the REAL guard module against a fixture project (tests/cmake/
    # path_define_guard) with a real `cmake` child on every gate run. Both
    # are copied next to kaarne_tests.exe (this file never overrides
    # RUNTIME_OUTPUT_DIRECTORY, so that is CMAKE_BINARY_DIR) at CONFIGURE
    # time -- configure_file() makes each source a configure dependency, so
    # an edit to the module or fixture re-copies on the next build, and the
    # copy the test runs is always byte-identical to the module this very
    # configure enforced with. The cmake/ninja executables the test needs go
    # in a plain data file beside them: the same "runtime-resolved sibling
    # file, never a compiled-in path" rule the guard itself enforces.
    set(_kaarne_pd_dir "${CMAKE_BINARY_DIR}/kaarne-path-define-guard")
    # The guard's own last-run.txt is rewritten by its DEFERRED call at the
    # end of this configure; deleting it here (outside the module) first
    # means a removed include(KaarneNoPathDefines) leaves NO marker, instead
    # of a stale one from an earlier configure that the test would accept.
    file(REMOVE "${_kaarne_pd_dir}/last-run.txt")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Cmake/KaarneNoPathDefines.cmake"
        "${_kaarne_pd_dir}/KaarneNoPathDefines.cmake" COPYONLY)
    # tests/build_info_script_test.cpp drives the
    # REAL build-identity script from here too.
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Cmake/KaarneGenBuildInfo.cmake"
        "${_kaarne_pd_dir}/KaarneGenBuildInfo.cmake" COPYONLY)
    # The env-spelling helper beside the guard module's copy (which includes it); Deps/Postgres.cmake
    # in the same place relative to it, and this file's own text, for tests/cmake_env_spelling_test.cpp.
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Cmake/KaarneEnv.cmake"
        "${_kaarne_pd_dir}/KaarneEnv.cmake" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Cmake/Deps/Postgres.cmake"
        "${_kaarne_pd_dir}/Deps/Postgres.cmake" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "${_kaarne_pd_dir}/CMakeLists.root.txt" COPYONLY)
    foreach(_kaarne_pd_fixture_file IN ITEMS CMakeLists.txt fixture_tu.cxx)
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/path_define_guard/${_kaarne_pd_fixture_file}"
            "${_kaarne_pd_dir}/fixture/${_kaarne_pd_fixture_file}" COPYONLY)
    endforeach()
    if (CMAKE_GENERATOR MATCHES "Ninja")
        set(_kaarne_pd_ninja "${CMAKE_MAKE_PROGRAM}")
    else()
        find_program(KAARNE_PD_NINJA_EXECUTABLE ninja)
        set(_kaarne_pd_ninja "${KAARNE_PD_NINJA_EXECUTABLE}")
    endif()
    file(CONFIGURE OUTPUT "${_kaarne_pd_dir}/tools.txt"
        CONTENT "cmake=${CMAKE_COMMAND}\nninja=${_kaarne_pd_ninja}\n")
    Target_Set_Warnings(kaarne_tests ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    if (CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
        # Incremental linking exists to make *repeated small-edit*
        # relinks cheap by padding the .exe/.pdb for future in-place patching —
        # that's not this binary's story once a shared object cache is
        # in front of it, since the object graph is already reused across
        # worktrees and a from-scratch link here is cheap regardless. The
        # padding itself is pure per-worktree residue: kaarne_tests.ilk
        # is the single largest link-output file on disk, for a
        # feature this binary never benefits from (nobody edit/attach/relinks
        # kaarne_tests.exe in place the way you would kaarne.exe across a
        # debugging session). /INCREMENTAL:NO removes the .ilk entirely and
        # also shrinks the resulting .pdb (no reserved incremental slack) —
        # kaarne_tests.exe keeps a full, non-stripped, non-FASTLINK PDB (hard
        # constraint: CLion/VS attach + breakpoints must keep working).
        target_link_options(kaarne_tests PRIVATE /INCREMENTAL:NO)
    endif()

    # The fake stream-json harness process
    # tests/process_supervisor_test.cpp's own control_request round-trip
    # test spawns via AgentProcess::spawn (see FakeClaudeHarness.cpp's own
    # header comment). Test-only, same minimal no-library-links shape as
    # kaarne-interrupt-helper above, and built into the SAME output
    # directory as kaarne_tests.exe (no RUNTIME_OUTPUT_DIRECTORY override
    # anywhere in this file) so that test can resolve it as a sibling of
    # its own running executable, the same convention
    # interrupt_helper_path() (ProcessSupervisor.cpp) already established.
    add_executable(kaarne-fake-claude-harness
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeClaudeHarness.cpp"
    )
    Target_Set_Warnings(kaarne-fake-claude-harness ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

    # A deterministic Codex app-server
    # stand-in (newline-delimited JSON-RPC over stdio, no model, no network)
    # the codex_* tests spawn via AgentProcess::spawn, resolved as a sibling
    # of kaarne_tests.exe exactly like kaarne-fake-claude-harness above.
    add_executable(kaarne-fake-codex-app-server
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeCodexAppServer.cpp"
    )
    target_link_libraries(kaarne-fake-codex-app-server PRIVATE nlohmann_json::nlohmann_json)
    Target_Set_Warnings(kaarne-fake-codex-app-server ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    add_dependencies(kaarne_tests kaarne-fake-codex-app-server)

    # A real, spawnable stand-in for kaarne's own
    # /d1trimfile-patched sccache fork (see FakeSccacheFork.cpp's own
    # header comment for the exact --show-stats/--start-server/
    # --stop-server shapes it answers), so worktree_test.cpp can exercise
    # ensure_kaarne_sccache_server()/cache_stats()/provision_worktree()
    # end-to-end against an isolated test port with a real process, never
    # a real sccache binary. Same minimal, no-library-links shape and same
    # output directory as kaarne-fake-claude-harness above.
    add_executable(kaarne-fake-sccache-fork
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeSccacheFork.cpp"
    )
    Target_Set_Warnings(kaarne-fake-sccache-fork ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})

    # Same "kaarne_tests.exe can't exist without its own sibling fixture"
    # dependency as kaarne-fake-claude-harness's own add_dependencies below
    # -- a test that resolves kaarne-fake-sccache-fork.exe as a sibling of
    # kaarne_tests.exe must never hit a missing-fixture FATAL ERROR on a
    # fresh worktree's first-ever `ninja -C build kaarne_tests`.
    add_dependencies(kaarne_tests kaarne-fake-sccache-fork)

    # daemon_shutdown_trail_test.cpp's
    # real-Ctrl+C case launches kaarne.exe through this, so the child starts
    # with Ctrl+C enabled regardless of the inherited "ignore CTRL_C"
    # console flag of whatever launched kaarne_tests.exe (see
    # CtrlCTrampoline.cpp's header). Same minimal shape and sibling-of-
    # kaarne_tests.exe placement as the two fixtures around it.
    if(WIN32)
        add_executable(kaarne-test-ctrlc-trampoline
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/CtrlCTrampoline.cpp"
        )
        Target_Set_Warnings(kaarne-test-ctrlc-trampoline ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
        add_dependencies(kaarne_tests kaarne-test-ctrlc-trampoline)
        # The fake daemon (see FakeDaemonStandin.cpp's header).
        add_executable(kaarne-test-fake-daemon
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/FakeDaemonStandin.cpp"
        )
        Target_Set_Warnings(kaarne-test-fake-daemon ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
        add_dependencies(kaarne_tests kaarne-test-fake-daemon)
        # A foreign thread that exits after the CRT's own teardown, in a
        # binary carrying kaarne's thread-locals (TlsExitAfterCrtTeardown.cpp's header). Links what kaarne links,
        # never doctest (doctest has thread_locals of its own).
        # KaarneInitHooks/KaarneInitMcpJson: exe-only sources Worktree.cpp calls (kaarne and kaarne_tests compile them too).
        add_executable(kaarne-test-tls-exit "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/TlsExitAfterCrtTeardown.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitHooks.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitMcpJson.cpp")
        target_link_libraries(kaarne-test-tls-exit PRIVATE kaarne_mcp kaarne_model_host kaarne_remote_access cpp_httplib)
        Target_Set_Warnings(kaarne-test-tls-exit ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
        add_dependencies(kaarne_tests kaarne-test-tls-exit)
        # A worker-thread std::bad_alloc after the daemon's own
        # Platform::suppress_crash_dialogs() (AbortNoDialogChild.cpp's header). Compiles the production Signals backend
        # directly, nothing else -- and never doctest, which hides the CRT's abort dialog on its own.
        add_executable(kaarne-test-abort-child "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/AbortNoDialogChild.cpp"
            "${KAARNE_PLATFORM_BACKEND_DIR}/Signals.cpp")
        target_include_directories(kaarne-test-abort-child PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        Target_Set_Warnings(kaarne-test-abort-child ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
        add_dependencies(kaarne_tests kaarne-test-abort-child)
    endif()

    # A tiny, dedicated CreateProcess-only stand-in for
    # tests/support/SelfSleep.hpp's self-sleep commands (self_sleep_standin_
    # path()), replacing the renamed/copied (large) kaarne_tests.exe
    # (self_test_binary_as) wherever a caller needs a FEW-KB, real-ping.exe
    # -sized process instead -- see SelfSleepStandin.cpp's own header
    # comment for the two reliability problems
    # this removes (a process-name-keyed scanner rule on the literal name
    # "kaarne_tests.exe" only; `start /b`-ing a large binary measurably less
    # reliable than a small one under load). Same minimal, no-library-links
    # shape and same output directory as kaarne-fake-claude-harness above.
    add_executable(kaarne-test-selfsleep
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/SelfSleepStandin.cpp"
    )
    Target_Set_Warnings(kaarne-test-selfsleep ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    # Same "kaarne_tests.exe can't exist without its own sibling fixture"
    # reasoning as kaarne-fake-claude-harness/kaarne-fake-sccache-fork above --
    # a test that resolves kaarne-test-selfsleep.exe as a sibling of
    # kaarne_tests.exe must never hit a missing-fixture failure on a fresh
    # worktree's first-ever build.
    add_dependencies(kaarne_tests kaarne-test-selfsleep)

    # tests/agent_host_test.cpp's real-process cases run
    # the REAL kaarne-agent-host (a sibling of kaarne_tests.exe, like kaarne-index below) over this stub child /
    # launcher (see AgentHostStub.cpp's header). No library links: plain OS calls, small and fast to spawn.
    add_executable(kaarne-test-agent-host-stub
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/AgentHostStub.cpp"
    )
    Target_Set_Warnings(kaarne-test-agent-host-stub ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    add_dependencies(kaarne_tests kaarne-test-agent-host-stub kaarne-agent-host)
    # The adopt/replay cases' child -- numbered NDJSON lines (SeqEmitter.cpp's header).
    add_executable(kaarne-test-seq-emitter "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/SeqEmitter.cpp")
    Target_Set_Warnings(kaarne-test-seq-emitter ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    add_dependencies(kaarne_tests kaarne-test-seq-emitter)

    # Three process_supervisor_test.cpp TEST_CASEs
    # (AgentProcess::interrupt control_request round-trip) REQUIRE(std::
    # filesystem::exists(harness_path)) at runtime, resolving
    # kaarne-fake-claude-harness.exe as a sibling of kaarne_tests.exe
    # (fake_claude_harness_path(), same file). `ninja -C build kaarne_tests`
    # alone never builds that sibling target, so a fresh worktree's
    # first-ever build would FATAL ERROR those three cases out on a
    # missing fixture, not a real product failure. This dependency means
    # kaarne_tests.exe can't exist without kaarne-fake-claude-harness.exe
    # sitting right next to it.
    add_dependencies(kaarne_tests kaarne-fake-claude-harness)

    # tests/kaarne_index_cli_test.cpp
    # runs the REAL kaarne-index binary as a child, resolved as a sibling of
    # kaarne_tests.exe. Same "kaarne_tests.exe can't exist without its sibling"
    # dependency as the fixtures above, so a fresh worktree's first
    # `ninja kaarne_tests` never hits a missing-binary failure.
    add_dependencies(kaarne_tests kaarne-index kaarne-interrupt-helper)
    # tests/binaries_version_test.cpp runs kaarne-index, kaarne-interrupt-helper and kaarne-agent-host
    # (the last already a dependency above) with --version.

    # known_flaky_kaarne_tests compiles this same
    # tests/process_supervisor_test.cpp (it's KAARNE_TEST_SOURCES minus
    # tests/main.cpp, see above), but its only "known_flaky"-tagged
    # TEST_CASE in that file (the real Ctrl+C-through-
    # kaarne-interrupt-helper one) spawns findstr.exe directly and never
    # calls fake_claude_harness_path() -- the three cases that DO need
    # kaarne-fake-claude-harness.exe are deliberately NOT tagged
    # known_flaky (see that file's own comment on why), so they never run
    # under known_flaky_kaarne_tests.exe's suite filter. No
    # add_dependencies needed on that target.

    # Not doctest_discover_tests() — its POST_BUILD discovery script
    # (scripts/cmake/doctest.cmake) mis-parses this project's multi-line
    # --list-test-cases output on this CMake/doctest version pairing,
    # merging every test case past the first into one garbled add_test()
    # call ("add_test called with incorrect number of arguments"). The test
    # binary's own output is completely correct — this is a bug in the
    # discovery script itself, not in the tests.
    #
    # Sharded ctest registration instead:
    # reads tests/shard-map.json (measured per-file seconds/cases/tier —
    # scripts/measure-tests.sh) at configure time and greedily bin-packs
    # the files into KAARNE_TEST_SHARDS shards (largest file first, always
    # into the currently-lightest shard — same algorithm as
    # scripts/run-tests.sh/.ps1, so a `ctest -jN` shard and a
    # `run-tests.sh --shards N` shard land on the same partition for the
    # same N), registering one add_test() per shard so `ctest -j N` gets
    # real parallelism; doctest's own report still gives full per-case
    # detail on any shard's failure.
    #
    # Not file(READ)+string(JSON ...): that needs CMake >= 3.19 and this
    # project's cmake_minimum_required (at the top of this file) is 3.12..4.0.
    # shard-map.json's per-file objects are simple and flat enough that a
    # plain regex extraction works back to 3.12 with no extra
    # configure-time dependency (no python/execute_process) and no second
    # generated artifact that would need to be kept in sync with the JSON
    # by hand.
    set(KAARNE_TEST_SHARDS "16" CACHE STRING
        "Number of ctest shards to bin-pack tests/shard-map.json into (doc 67 Q2 default: max(2, cores/2) — 16 on this box's 32 logical cores)")
    set(KAARNE_SHARD_MAP_JSON "${CMAKE_CURRENT_SOURCE_DIR}/tests/shard-map.json")

    if(KAARNE_TEST_SHARDS LESS 1)
        message(FATAL_ERROR "KAARNE_TEST_SHARDS must be >= 1, got ${KAARNE_TEST_SHARDS}")
    endif()

    file(READ "${KAARNE_SHARD_MAP_JSON}" _kaarne_shard_json_raw)
    string(REGEX REPLACE "[\r\n]+" " " _kaarne_shard_json_flat "${_kaarne_shard_json_raw}")
    string(REGEX MATCHALL "\"file\": \"[^\"]+\", *\"seconds\": [0-9.]+, *\"cases\": [0-9]+, *\"tier\": \"[a-z]+\""
           _kaarne_shard_entries "${_kaarne_shard_json_flat}")
    list(LENGTH _kaarne_shard_entries _kaarne_shard_entry_count)
    if(_kaarne_shard_entry_count EQUAL 0)
        message(FATAL_ERROR "kaarne_tests sharding: parsed 0 file entries from ${KAARNE_SHARD_MAP_JSON} — format changed?")
    endif()

    # Parse each entry -> parallel name/ms lists, ms as an integer (CMake's
    # math() is integer-only) so the bin-pack comparisons below are exact.
    set(_kaarne_shard_names "")
    set(_kaarne_shard_ms "")
    foreach(_kaarne_entry ${_kaarne_shard_entries})
        string(REGEX REPLACE ".*\"file\": \"([^\"]+)\".*" "\\1" _kaarne_name "${_kaarne_entry}")
        string(REGEX REPLACE ".*\"seconds\": ([0-9.]+).*" "\\1" _kaarne_secs "${_kaarne_entry}")
        string(REGEX MATCH "^([0-9]+)(\\.([0-9]+))?$" _kaarne_secs_match "${_kaarne_secs}")
        set(_kaarne_int "${CMAKE_MATCH_1}")
        set(_kaarne_frac "${CMAKE_MATCH_3}")
        string(SUBSTRING "${_kaarne_frac}000" 0 3 _kaarne_frac3)
        math(EXPR _kaarne_ms "${_kaarne_int} * 1000 + ${_kaarne_frac3}")
        list(APPEND _kaarne_shard_names "${_kaarne_name}")
        list(APPEND _kaarne_shard_ms "${_kaarne_ms}")
    endforeach()

    # Membership from the filesystem, CMake-side: a tests/*_test.cpp file added after
    # shard-map.json was last regenerated is otherwise never registered in
    # ANY add_test() shard, silently excluded from `ctest -j N` forever. This
    # is the lighter, WARNING-only treatment (not scheduling): folding an
    # unmapped file into the bin-pack above would mean re-running the
    # selection-sort/greedy-pack loop with a synthetic zero-duration entry,
    # which would push this block well past a reasonable size
    # for the scheduling version — a configure-time message(WARNING) naming
    # the file(s) is the accepted fallback, matching what run-tests.sh's own
    # --strict-map does (loud, never silent) without the extra complexity.
    file(GLOB _kaarne_disk_test_files RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/tests"
         "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
    set(_kaarne_unmapped_files "")
    foreach(_kaarne_disk_f ${_kaarne_disk_test_files})
        list(FIND _kaarne_shard_names "${_kaarne_disk_f}" _kaarne_found_idx)
        if(_kaarne_found_idx EQUAL -1)
            list(APPEND _kaarne_unmapped_files "${_kaarne_disk_f}")
        endif()
    endforeach()
    if(_kaarne_unmapped_files)
        message(WARNING "kaarne_tests sharding: tests/*_test.cpp file(s) on disk but absent from "
                "${KAARNE_SHARD_MAP_JSON} -- excluded from every ctest shard until the map is "
                "regenerated (scripts/measure-tests.sh): ${_kaarne_unmapped_files}")
    endif()

    list(LENGTH _kaarne_shard_names _kaarne_file_count)
    math(EXPR _kaarne_last_idx "${_kaarne_file_count} - 1")

    # Selection sort by ms descending, tracked as a permutation of indices
    # (CMake lists have no "sort by external key" primitive, and swapping
    # list elements in place is awkward — tracking a `used` flag per index
    # and re-scanning for the current max is simpler). File count is <=~90
    # so the O(n^2) scan is configure-time noise (a few ms).
    set(_kaarne_used "")
    foreach(_i RANGE 0 ${_kaarne_last_idx})
        list(APPEND _kaarne_used 0)
    endforeach()
    set(_kaarne_sorted_idx "")
    foreach(_pick RANGE 0 ${_kaarne_last_idx})
        set(_kaarne_best_i -1)
        set(_kaarne_best_ms -1)
        foreach(_i RANGE 0 ${_kaarne_last_idx})
            list(GET _kaarne_used ${_i} _kaarne_is_used)
            if(_kaarne_is_used EQUAL 0)
                list(GET _kaarne_shard_ms ${_i} _kaarne_cur_ms)
                if(_kaarne_cur_ms GREATER _kaarne_best_ms)
                    set(_kaarne_best_ms ${_kaarne_cur_ms})
                    set(_kaarne_best_i ${_i})
                endif()
            endif()
        endforeach()
        list(APPEND _kaarne_sorted_idx ${_kaarne_best_i})
        list(REMOVE_AT _kaarne_used ${_kaarne_best_i})
        list(INSERT _kaarne_used ${_kaarne_best_i} 1)
    endforeach()

    # Greedy bin-pack: largest file first, always into the currently
    # lightest of the KAARNE_TEST_SHARDS bins.
    foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
        set(_kaarne_bin_total_${_s} 0)
        set(_kaarne_bin_files_${_s} "")
    endforeach()
    foreach(_idx ${_kaarne_sorted_idx})
        list(GET _kaarne_shard_names ${_idx} _kaarne_f_name)
        list(GET _kaarne_shard_ms ${_idx} _kaarne_f_ms)
        set(_kaarne_min_bin 1)
        set(_kaarne_min_total ${_kaarne_bin_total_1})
        foreach(_s RANGE 2 ${KAARNE_TEST_SHARDS})
            if(_kaarne_bin_total_${_s} LESS _kaarne_min_total)
                set(_kaarne_min_total ${_kaarne_bin_total_${_s}})
                set(_kaarne_min_bin ${_s})
            endif()
        endforeach()
        list(APPEND _kaarne_bin_files_${_kaarne_min_bin} ${_kaarne_f_name})
        math(EXPR _kaarne_new_total "${_kaarne_bin_total_${_kaarne_min_bin}} + ${_kaarne_f_ms}")
        set(_kaarne_bin_total_${_kaarne_min_bin} ${_kaarne_new_total})
    endforeach()

    set(_kaarne_predicted_max_ms 0)
    foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
        if(_kaarne_bin_total_${_s} GREATER _kaarne_predicted_max_ms)
            set(_kaarne_predicted_max_ms ${_kaarne_bin_total_${_s}})
        endif()
    endforeach()
    message(STATUS "kaarne_tests: ${KAARNE_TEST_SHARDS} ctest shards, predicted max shard ~${_kaarne_predicted_max_ms} ms (doc 67 §6 Q2 plateau)")

    foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
        list(LENGTH _kaarne_bin_files_${_s} _kaarne_bin_count)
        if(_kaarne_bin_count EQUAL 0)
            message(STATUS "kaarne_tests_shard${_s}: 0 files assigned (KAARNE_TEST_SHARDS > file count?) — not registered")
            continue()
        endif()
        # Anchor on a path separator, not bare "*<filename>" -- doctest's -sf
        # match is a plain suffix glob and this suite has real
        # filename-is-a-suffix-of-another collisions ("search_test.cpp" is a
        # suffix of "file_search_test.cpp"; "json_test.cpp" is a suffix of
        # "kaarne_init_mcp_json_test.cpp"). Listing both separators (comma =
        # OR in doctest's filter syntax) is correct regardless of whether
        # __FILE__ came out backslash- or forward-slash-style. See
        # scripts/run-tests.sh's build_sf_arg().
        set(_kaarne_sf_arg "")
        foreach(_f ${_kaarne_bin_files_${_s}})
            if(_kaarne_sf_arg STREQUAL "")
                set(_kaarne_sf_arg "*/${_f},*\\${_f}")
            else()
                set(_kaarne_sf_arg "${_kaarne_sf_arg},*/${_f},*\\${_f}")
            endif()
        endforeach()
        add_test(NAME "kaarne_tests_shard${_s}" COMMAND kaarne_tests "-sf=${_kaarne_sf_arg}")
    endforeach()

    # known_flaky_kaarne_tests: the Windows console-attachment-flaky Ctrl+C
    # interrupt tests,
    # tagged into doctest's "known_flaky" suite at their TEST_CASE sites
    # (agent_session_registry_test.cpp, process_supervisor_test.cpp,
    # orchestrator_tool_test.cpp), pulled into their own binary so a plain
    # kaarne_tests.exe run — the way every Implementer/Verifier/CI invokes
    # it — never has to match failures against a pinned-name list by hand;
    # tests/main.cpp excludes "known_flaky" by default. Same source list as
    # kaarne_tests, minus tests/main.cpp, plus this target's own
    # main_known_flaky.cpp (whose main() does the inverse: includes ONLY
    # that suite). Deliberately NOT registered via add_test()/ctest — this
    # is a manual, occasional check, never a required-green gate.
    set(KAARNE_FLAKY_TEST_SOURCES ${KAARNE_TEST_SOURCES})
    list(REMOVE_ITEM KAARNE_FLAKY_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tests/main.cpp")
    # EXCLUDE_FROM_ALL: this target is a manual, occasional
    # check (see the comment above — never ctest-registered, never a
    # required-green gate), so a plain `cmake --build build` / `ninja -C
    # build` does not pay to build+link a second large test binary +
    # its PDB/ILK every time. The target itself stays fully defined
    # and buildable: `ninja -C build known_flaky_kaarne_tests` (and the
    # combined `ninja -C build kaarne_tests known_flaky_kaarne_tests`) still names it explicitly, which builds
    # an EXCLUDE_FROM_ALL target exactly as if it were in `all` — only the
    # *default*, no-target-named invocation skips it.
    add_executable(known_flaky_kaarne_tests EXCLUDE_FROM_ALL ${KAARNE_FLAKY_TEST_SOURCES}
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/main_known_flaky.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneIndexRemote.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/AdminCli.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/DaemonControl.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitHooks.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/ClaudeMdSection.cpp"
        "${CMAKE_BINARY_DIR}/generated/kaarne/ClaudeMdSectionTemplate.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/KaarneInitMcpJson.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/SetupWizard.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kaarne/Doctor.cpp"
        ${KAARNE_CLI_SOURCES}
    )
    # The same libraries as kaarne_tests -- kaarne_model_host too (TopLevelRoute.cpp's
    # classify_top_level/known_command_words, ModelHost::parse_verb/verb_name), else this target does not link.
    target_link_libraries(known_flaky_kaarne_tests PRIVATE kaarne_mcp kaarne_orchestrator kaarne_model_host kaarne_remote_access kaarne_agent_host doctest cpp_httplib)
    Target_Set_Warnings(known_flaky_kaarne_tests ${ENABLE_WARNINGS} ${ENABLE_WARNINGS_AS_ERRORS})
    if (CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
        # Same /INCREMENTAL:NO reasoning as kaarne_tests above
        # (kills the .ilk, shrinks the .pdb), PLUS /DEBUG:FASTLINK — nobody
        # attaches a debugger to known_flaky_kaarne_tests.exe (it exists
        # purely to occasionally run the Windows console-attachment-flaky
        # Ctrl+C cases in isolation; a real debugging session for one of
        # those cases works from source/kaarne_tests.exe, not this binary).
        # FASTLINK replaces the large merged PDB with a small pointer PDB
        # into the already-present per-TU object debug info (CMakeFiles/
        # known_flaky_kaarne_tests.dir/vc140.pdb) — NOT self-contained (it
        # needs that directory to still be on disk), which is exactly why
        # this is reserved for the one binary that need not stay fully
        # debuggable: kaarne.exe and kaarne_tests.exe are untouched by this flag.
        target_link_options(known_flaky_kaarne_tests PRIVATE /INCREMENTAL:NO /DEBUG:FASTLINK)
    endif()
endif()
