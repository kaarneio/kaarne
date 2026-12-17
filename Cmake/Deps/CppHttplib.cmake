# SPDX-License-Identifier: AGPL-3.0-or-later
# cpp-httplib's own CMakeLists.txt defaults HTTPLIB_USE_OPENSSL_IF_AVAILABLE /
# _ZLIB_ / _BROTLI_ / _ZSTD_ IF_AVAILABLE to ON (silent find_package calls that
# make the build machine-dependent), HTTPLIB_COMPILE=ON would shell out to
# split.py (a Python build-time dependency, same hazard class as
# tree-sitter-cpp's CLI regeneration), and HTTPLIB_INSTALL=ON injects install
# rules into kaarne's build. DOWNLOAD_ONLY + a plain INTERFACE target dodges
# all four at once — same pattern as every other third-party dependency here.
CPMAddPackage(
    NAME cpp_httplib
    GITHUB_REPOSITORY yhirose/cpp-httplib
    GIT_TAG v0.51.0
    DOWNLOAD_ONLY YES
)

add_library(cpp_httplib INTERFACE)
target_include_directories(cpp_httplib INTERFACE
    "${cpp_httplib_SOURCE_DIR}"
)
