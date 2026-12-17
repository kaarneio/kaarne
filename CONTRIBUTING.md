# Contributing to kaarne

We are not accepting code contributions yet; issues are welcome.

kaarne is licensed under the **GNU Affero General Public License,
version 3 or (at your option) any later version** (`AGPL-3.0-or-later`). The licence
text is `LICENSE`; the copyright holder line is in `NOTICE`.

## 1. Status of contributions

Code contributions are not accepted yet, and a pull request is not merged. Issues
are welcome: bug reports, questions and suggestions can be opened at
<https://github.com/kaarneio/kaarne>.

## 2. The SPDX header rule

Every **first-party source file** starts with one line naming its licence, in the
file's own comment syntax, and nothing else is required:

```
// SPDX-License-Identifier: AGPL-3.0-or-later      C, C++, Rust, JavaScript
# SPDX-License-Identifier: AGPL-3.0-or-later       shell, PowerShell, Python, CMake
REM SPDX-License-Identifier: AGPL-3.0-or-later     batch (.bat, .cmd)
```

- Put it on line 1, or on line 2 under a shebang (`#!...`). It must sit within the
  first 8 lines.
- The policy is **identifier only**: no `SPDX-FileCopyrightText` line and no
  per-file copyright or "all rights reserved" notice. The holder line exists once,
  in `NOTICE`, so a change of holder is one edit.
- Source files are `.cpp .hpp .h .c .cxx` (and the `.cpp.in` / `.hpp.in` templates),
  `.js .mjs`, `.rs`, `.py`, `.sh`, `.ps1`, `.cmake` / `CMakeLists.txt`, `.bat .cmd`.
  Data and configuration (JSON, Markdown, YAML, HTML, CSS, text) carry no header.
- Vendored or third-party files keep their own licence and get no header; they are
  listed in `THIRD_PARTY_NOTICES.md` (`web/vendor/`, `Cmake/CPM.cmake`).
- The maintainers' checks fail a change that leaves a first-party source file
  without the line, or that keeps a retired copyright header. Adding a new
  vendored file means listing it in `THIRD_PARTY_NOTICES.md` in the same change.
