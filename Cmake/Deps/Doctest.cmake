# SPDX-License-Identifier: AGPL-3.0-or-later
# doctest — single header, no build-time codegen, fetched under the same
# DOWNLOAD_ONLY pattern as every other dependency here. A real dependency here
# is worth it — kaarne's hand-roll-first disposition is for things with no good
# existing option (the JSON-RPC transport, no C++ MCP SDK); a test framework
# is the opposite case, same as JSON/tree-sitter/SQLite.
#
# The ENABLE_TESTING gate lives HERE, not around
# the root's include() call — the root just includes this file
# unconditionally, so each dependency file owns its own on/off condition
# instead of the root file needing to remember which ones are optional.
if (ENABLE_TESTING)
    CPMAddPackage(
        NAME doctest
        GITHUB_REPOSITORY doctest/doctest
        GIT_TAG v2.4.11
        DOWNLOAD_ONLY YES
    )
    add_library(doctest INTERFACE)
    target_include_directories(doctest INTERFACE
        "${doctest_SOURCE_DIR}"
    )
endif()
