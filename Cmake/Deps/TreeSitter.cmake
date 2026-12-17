# SPDX-License-Identifier: AGPL-3.0-or-later
# tree-sitter runtime + tree-sitter-cpp + tree-sitter-gdscript +
# tree-sitter-rust + tree-sitter-typescript grammars, all fetched
# DOWNLOAD_ONLY and built as plain C sources here rather than using any of
# the repos' own CMakeLists.txt:
#   - tree-sitter/tree-sitter has no top-level CMakeLists.txt at all — the
#     runtime is distributed as a single amalgamation file (lib/src/lib.c)
#     meant to be compiled directly by the consumer.
#   - tree-sitter-cpp's own CMakeLists.txt shells out to the `tree-sitter`
#     CLI to regenerate src/parser.c from grammar.json. That CLI isn't
#     installed here, and parser.c already ships pre-generated in the
#     checked-out source — building it directly sidesteps that dependency
#     entirely rather than risk the custom command firing.
#   - tree-sitter-gdscript is pinned to a commit, not the newest tag
#     (v6.1.0) — that tag predates Godot-4-targeted
#     fixes this grammar needs. This SHA is the "regenerate parser" commit,
#     so src/parser.c is provably in sync with grammar.js. Same
#     CLI-regeneration hazard as tree-sitter-cpp, same DOWNLOAD_ONLY fix.
#   - tree-sitter-rust and tree-sitter-typescript (both first-party
#     tree-sitter org repos, same tier as tree-sitter-cpp): same
#     CLI-regeneration hazard, same DOWNLOAD_ONLY fix. Verified against each
#     tag's own CMakeLists.txt/tree: both ship pre-generated
#     src/parser.c + src/scanner.c, plain C, no shared "common/" include
#     needed at compile time. tree-sitter-typescript is ONE repo containing
#     TWO grammars in sibling subdirectories (typescript/, tsx/) — "TSX and
#     TypeScript are actually two different dialects" per upstream — hence
#     one CPMAddPackage feeding two grammar targets below.
#   - tree-sitter-java (first-party tree-sitter org repo, same tier
#     as the above): same DOWNLOAD_ONLY rationale. Verified against v0.23.5's
#     own tree: ships only src/parser.c, no scanner.c at all —
#     simplest grammar target in this file.
#   - tree-sitter-markdown (tree-sitter-grammars org — the same
#     "grammars too niche/unmaintained for the tree-sitter org itself"
#     home GDScript's repo lives in): same DOWNLOAD_ONLY rationale. Verified
#     against v0.5.3's own tree: the repo ships TWO grammars in
#     sibling subdirectories, same shape as tree-sitter-typescript above —
#     tree-sitter-markdown/ (block grammar: document/section/heading
#     structure) and tree-sitter-markdown-inline/ (emphasis/links inside
#     text runs, via a second included-ranges parse). Only the block
#     grammar is built here — the inline
#     grammar isn't needed for v1 and stays parked. tree-sitter-markdown/src
#     ships pre-generated parser.c + scanner.c, both plain C (verified:
#     scanner.c includes only tree_sitter/parser.h + libc headers, no
#     "common/" dependency at compile time despite the repo having one —
#     common/ only feeds code GENERATION, already done in the checked-out
#     parser.c).
set(KAARNE_TS_RUNTIME_VERSION "v0.26.11")
set(KAARNE_TS_CPP_GRAMMAR_VERSION "v0.23.4")
set(KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION "c5c8fa4861b5a4f04a7e60d97587fc3b6cc5639e")
set(KAARNE_TS_RUST_GRAMMAR_VERSION "v0.24.2")
set(KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION "v0.23.2")
set(KAARNE_TS_JAVA_GRAMMAR_VERSION "v0.23.5")
set(KAARNE_TS_MARKDOWN_GRAMMAR_VERSION "v0.5.3")

CPMAddPackage(
    NAME tree_sitter
    GITHUB_REPOSITORY tree-sitter/tree-sitter
    GIT_TAG ${KAARNE_TS_RUNTIME_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_cpp
    GITHUB_REPOSITORY tree-sitter/tree-sitter-cpp
    GIT_TAG ${KAARNE_TS_CPP_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_gdscript
    GITHUB_REPOSITORY PrestonKnopp/tree-sitter-gdscript
    GIT_TAG ${KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_rust
    GITHUB_REPOSITORY tree-sitter/tree-sitter-rust
    GIT_TAG ${KAARNE_TS_RUST_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_typescript
    GITHUB_REPOSITORY tree-sitter/tree-sitter-typescript
    GIT_TAG ${KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_java
    GITHUB_REPOSITORY tree-sitter/tree-sitter-java
    GIT_TAG ${KAARNE_TS_JAVA_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

CPMAddPackage(
    NAME tree_sitter_markdown
    GITHUB_REPOSITORY tree-sitter-grammars/tree-sitter-markdown
    GIT_TAG ${KAARNE_TS_MARKDOWN_GRAMMAR_VERSION}
    DOWNLOAD_ONLY YES
)

add_library(tree_sitter_runtime STATIC
    "${tree_sitter_SOURCE_DIR}/lib/src/lib.c"
)
target_include_directories(tree_sitter_runtime PUBLIC
    "${tree_sitter_SOURCE_DIR}/lib/include"
)
# lib.c's own includes (unicode.h -> unicode/utf8.h -> "unicode/umachine.h")
# only resolve if lib/src itself is on the include path — tree-sitter's own
# upstream CMakeLists.txt (lib/CMakeLists.txt) sets exactly this as PRIVATE.
# MSVC's quote-include search walks the whole #include chain's directories
# and finds lib/src/unicode/umachine.h via unicode.h's own directory even
# without this, which is why this was silently fine on Windows; GCC only
# searches the *including file's own* directory for quote includes and
# fails without it.
target_include_directories(tree_sitter_runtime PRIVATE
    "${tree_sitter_SOURCE_DIR}/lib/src"
)
set_target_properties(tree_sitter_runtime PROPERTIES C_STANDARD 11)
# Attached to the runtime target itself as an
# INTERFACE compile definition, rather than ferried as a root-level
# variable 250+ lines down to a monolithic kaarne_core's own compile
# definitions — whoever links this target gets the version macro
# automatically, and Storage/SymbolStore.cpp's extraction-cache key can
# never drift from the pin it describes because there is no second place
# left to keep in sync by hand.
target_compile_definitions(tree_sitter_runtime INTERFACE
    KAARNE_TS_RUNTIME_VERSION="${KAARNE_TS_RUNTIME_VERSION}"
)

add_library(tree_sitter_cpp_grammar STATIC
    "${tree_sitter_cpp_SOURCE_DIR}/src/parser.c"
    "${tree_sitter_cpp_SOURCE_DIR}/src/scanner.c"
)
target_include_directories(tree_sitter_cpp_grammar PRIVATE
    "${tree_sitter_cpp_SOURCE_DIR}/src"
)
set_target_properties(tree_sitter_cpp_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_cpp_grammar INTERFACE
    KAARNE_TS_CPP_GRAMMAR_VERSION="${KAARNE_TS_CPP_GRAMMAR_VERSION}"
)

add_library(tree_sitter_gdscript_grammar STATIC
    "${tree_sitter_gdscript_SOURCE_DIR}/src/parser.c"
    "${tree_sitter_gdscript_SOURCE_DIR}/src/scanner.c"
)
target_include_directories(tree_sitter_gdscript_grammar PRIVATE
    "${tree_sitter_gdscript_SOURCE_DIR}/src"
)
set_target_properties(tree_sitter_gdscript_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_gdscript_grammar INTERFACE
    KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION="${KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION}"
)

add_library(tree_sitter_rust_grammar STATIC
    "${tree_sitter_rust_SOURCE_DIR}/src/parser.c"
    "${tree_sitter_rust_SOURCE_DIR}/src/scanner.c"
)
target_include_directories(tree_sitter_rust_grammar PRIVATE
    "${tree_sitter_rust_SOURCE_DIR}/src"
)
set_target_properties(tree_sitter_rust_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_rust_grammar INTERFACE
    KAARNE_TS_RUST_GRAMMAR_VERSION="${KAARNE_TS_RUST_GRAMMAR_VERSION}"
)

# One fetched repo (tree_sitter_typescript_SOURCE_DIR), two grammars in
# sibling subdirectories — each self-contained (own src/parser.c +
# src/scanner.c, no shared "common/" include needed to compile). Both
# targets carry the SAME version macro (one repo, one pin) — correct
# because the extraction cache key already includes the language name
# so "typescript" and "tsx" never collide despite sharing
# a grammar_version string.
add_library(tree_sitter_typescript_grammar STATIC
    "${tree_sitter_typescript_SOURCE_DIR}/typescript/src/parser.c"
    "${tree_sitter_typescript_SOURCE_DIR}/typescript/src/scanner.c"
)
target_include_directories(tree_sitter_typescript_grammar PRIVATE
    "${tree_sitter_typescript_SOURCE_DIR}/typescript/src"
)
set_target_properties(tree_sitter_typescript_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_typescript_grammar INTERFACE
    KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION="${KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION}"
)

add_library(tree_sitter_tsx_grammar STATIC
    "${tree_sitter_typescript_SOURCE_DIR}/tsx/src/parser.c"
    "${tree_sitter_typescript_SOURCE_DIR}/tsx/src/scanner.c"
)
target_include_directories(tree_sitter_tsx_grammar PRIVATE
    "${tree_sitter_typescript_SOURCE_DIR}/tsx/src"
)
set_target_properties(tree_sitter_tsx_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_tsx_grammar INTERFACE
    KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION="${KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION}"
)

add_library(tree_sitter_java_grammar STATIC
    "${tree_sitter_java_SOURCE_DIR}/src/parser.c"
)
target_include_directories(tree_sitter_java_grammar PRIVATE
    "${tree_sitter_java_SOURCE_DIR}/src"
)
set_target_properties(tree_sitter_java_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_java_grammar INTERFACE
    KAARNE_TS_JAVA_GRAMMAR_VERSION="${KAARNE_TS_JAVA_GRAMMAR_VERSION}"
)

# Block grammar only — tree-sitter-markdown-inline/ stays
# unbuilt, same one-repo-two-subdirectories shape as typescript/tsx above.
add_library(tree_sitter_markdown_grammar STATIC
    "${tree_sitter_markdown_SOURCE_DIR}/tree-sitter-markdown/src/parser.c"
    "${tree_sitter_markdown_SOURCE_DIR}/tree-sitter-markdown/src/scanner.c"
)
target_include_directories(tree_sitter_markdown_grammar PRIVATE
    "${tree_sitter_markdown_SOURCE_DIR}/tree-sitter-markdown/src"
)
set_target_properties(tree_sitter_markdown_grammar PROPERTIES C_STANDARD 11)
target_compile_definitions(tree_sitter_markdown_grammar INTERFACE
    KAARNE_TS_MARKDOWN_GRAMMAR_VERSION="${KAARNE_TS_MARKDOWN_GRAMMAR_VERSION}"
)
