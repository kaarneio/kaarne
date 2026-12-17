# Third-party notices

kaarne is `AGPL-3.0-or-later` (see `LICENSE`, `NOTICE`). It uses the
components below, each under its own licence. The components in the first table are *vendored*: their files are checked
into this repository; the others are downloaded at configure time by CMake (pinned
as shown in `Cmake/Deps/*.cmake`) and are not part of the source tree. For each
downloaded component the licence text that applies is the `LICENSE` file at the
pinned tag of the upstream repository; a binary release that links it carries that
notice.

## Vendored in this repository

Everything under `web/vendor/` plus `Cmake/CPM.cmake` is third-party code checked in as
received (the header of each file records the source URL, version and any edit). None of
it carries the project's SPDX line; each keeps the licence named below.

| Component | Where | Licence | Copyright / notes |
|---|---|---|---|
| marked 18.0.10 (ESM build) | `web/vendor/marked.js` | MIT | Copyright (c) 2018-2026, MarkedJS; copyright (c) 2011-2018, Christopher Jeffrey. Unmodified except that the trailing `sourceMappingURL` comment is removed. The full licence text (MIT, and the BSD-3-Clause "Markdown" licence of John Gruber that marked's own `LICENSE` file also carries) is in `licenses/THIRD_PARTY_LICENSES_WEB.txt`; the header of `web/vendor/marked.js` names the licence and holders but does not contain that text. |
| DOMPurify 3.4.14 (ESM build, `dist/purify.es.mjs`) | `web/vendor/dompurify.js` | Apache-2.0 (elected; upstream offers Apache-2.0 OR MPL-2.0) | The file header reads: "(c) Cure53 and other contributors | Released under the Apache license 2.0 and Mozilla Public License 2.0". Unmodified except for the removed `sourceMappingURL` comment. Source: https://github.com/cure53/DOMPurify/blob/3.4.14/LICENSE. It is the sanitiser for agent-authored markdown. kaarne uses and redistributes it under Apache-2.0; this election does not restrict the choice upstream offers to every recipient, and the MPL-2.0 text is kept alongside. Full text of both: `licenses/THIRD_PARTY_LICENSES_WEB.txt`. |
| highlight.js 11.10.0 core | `web/vendor/highlight.js` | BSD-3-Clause | Copyright (c) 2006, Ivan Sagalaev (per the file header; full text: https://github.com/highlightjs/highlight.js/blob/11.10.0/LICENSE). Pre-bundled to one ES module through esm.sh `?bundle` (CommonJS to ESM conversion only). Full text: `licenses/THIRD_PARTY_LICENSES_WEB.txt`. |
| highlight.js 11.10.0 language grammars: cpp, javascript, python, sql | `web/vendor/highlight-cpp.js`, `highlight-javascript.js`, `highlight-python.js`, `highlight-sql.js` | BSD-3-Clause | Same terms as the core (stated in each file header). Unmodified copies of highlight.js's own `es/languages/*.js`. Full text: `licenses/THIRD_PARTY_LICENSES_WEB.txt`. |
| qrcode-generator 1.4.4 (`qrcode.js`) | `web/vendor/qrcode.js` | MIT | Copyright (c) 2009 Kazuhiko Arase (licence notice kept in the file header). The UMD footer is replaced by `export default qrcode;`. "QR Code" is a registered trademark of DENSO WAVE INCORPORATED. Full text: `licenses/THIRD_PARTY_LICENSES_WEB.txt`. |
| CPM.cmake | `Cmake/CPM.cmake` | MIT | Copyright (c) 2019-2023 Lars Melchior and contributors. Licence text is in the file header. |
| Material Icons glyph paths (Google) | `web/dom.js` (`ICON_PATHS`), `web/views/sideMenu.js` (`PIN_PATH`) | Apache-2.0 | The path data of all 29 glyphs in `ICON_PATHS` and of `push_pin` in `PIN_PATH` is Google's Material Icons: https://github.com/google/material-design-icons at commit 10ecc14790612ca8fd164e3f4ffe9c16fc50d5b7, files `src/<category>/<name>/materialicons/24px.svg` (clock: `materialiconsoutlined`). Material names where the key differs: folder = folder_open, hub = device_hub, clipboard = assignment, jobs = sync, org = account_tree, diff = compare_arrows, plan = event_note, clock = schedule, wiki = menu_book, git = fork_right. Changed: only the path data of each icon is kept, as a string (the four paths of menu_book joined by a space); the SVG wrapper is not copied. Full text and change notice: `licenses/THIRD_PARTY_LICENSES_WEB.txt`. |

Both DOMPurify licences and BSD-3-Clause / MIT are compatible with distribution as part of
an `AGPL-3.0-or-later` work (DOMPurify is used under Apache-2.0).

## Fetched at build time (C and C++)

| Component | Pin | Licence |
|---|---|---|
| cpp-httplib (yhirose/cpp-httplib) | v0.51.0 | MIT |
| doctest (doctest/doctest), used only by the test suite, which is not part of the public source release | v2.4.11 | MIT |
| nlohmann/json | 3.11.3 | MIT |
| SQLite amalgamation | 3.53.4 (`sqlite-amalgamation-3530400`) | Public domain |
| tree-sitter runtime | v0.26.11 | MIT |
| tree-sitter-cpp | v0.23.4 | MIT |
| tree-sitter-rust | v0.24.2 | MIT |
| tree-sitter-typescript | v0.23.2 | MIT |
| tree-sitter-java | v0.23.5 | MIT |
| tree-sitter-markdown (tree-sitter-grammars) | v0.5.3 | MIT |
| tree-sitter-gdscript (PrestonKnopp) | commit `c5c8fa4861b5` | MIT |

## Loaded at run time, not shipped

- **PostgreSQL libpq**: only the public client headers are read at build time
  (`Cmake/Deps/Postgres.cmake`) and the library itself is loaded from the host system
  on the first PostgreSQL connection. It is not bundled or linked. Licence: PostgreSQL
  Licence (BSD-style).

## Desktop shell (`desktop/`, optional)

The Tauri 2 shell is built separately with Cargo and pulls Tauri and its Rust
dependency tree (mostly MIT or Apache-2.0, some Unicode-DFS-2016, ISC, BSD). The exact
set is the lock file `desktop/src-tauri/Cargo.lock`; a binary release of the shell
should ship the output of `cargo about` or `cargo license` for that lock file.

## First-party code kept in a sub-directory

`Dependencies/Threadix/` is a trimmed copy of the project owner's own threading
library. It is first-party code and is licensed `AGPL-3.0-or-later` like the rest of
the tree (its files carry the SPDX line).

## Test data

The test suite and its fixtures are not included in this release.

## Keeping this file current

Adding a vendored file or a new `CPMAddPackage` pin means adding a row here in the same
change (see `CONTRIBUTING.md`).
