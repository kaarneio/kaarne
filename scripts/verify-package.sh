#!/usr/bin/env sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Checks a kaarne release archive for completeness. Exit 0 = pass, exit 1 =
# fail, with every problem named on stderr.
#
#   verify-package.sh <kaarne-<version>-linux-<arch>.tar.gz | kaarne-<version>-windows-<arch>.zip>
#
# Lists the archive and fails naming each REQUIRED file that is missing, then
# extracts it to a temp dir and checks MANIFEST.json: every listed file
# present with a matching sha256, and no file in the archive the manifest does
# not list. The required lists below must match what package-release.sh
# (Linux) and package-release.ps1 (Windows) stage — change them together.
# Windows counterpart for a .zip with no unzip around: verify-package.ps1.
# A .zip also gets its binaries' PE import tables read: every packaged .exe and
# .dll, failing naming each Visual C++ runtime DLL one of them needs that is not
# shipped beside it (without it the binary exits 0xC0000135 on a machine with no
# VC++ redistributable); a file with those extensions that is no readable PE
# image fails too.
# Then every packaged binary is run with --version from the extracted tree: each must exit 0
# and print the version in the archive's VERSION file (kaarne prints "<name> <version> (<commit>, built
# <UTC>)", <name> being kaarne, the version being the second word; the others print the bare version). A .zip is run only on a Windows host;
# KAARNE_VERIFY_SKIP_VERSION_SMOKE=1 skips the run (a fixture archive of stand-in binaries, scripts/selftest-release.sh).
set -eu

if [ $# -ne 1 ]; then
    echo "usage: $0 <archive.tar.gz|archive.zip>" >&2
    exit 1
fi
ARCHIVE="$1"
if [ ! -f "$ARCHIVE" ]; then
    echo "verify-package: archive not found: $ARCHIVE" >&2
    exit 1
fi

COMMON_REQUIRED="web/index.html
hooks/kaarne-guard-git.ps1
hooks/kaarne-guard-git.sh
hooks/kaarne-guard-kill.ps1
hooks/kaarne-guard-kill.py
hooks/kaarne-guard-kill.sh
hooks/kaarne-report-denial.sh
codex/rules/kaarne-guard.rules
charts/engineering-v1.json
charts/marketing-v1.json
MANIFEST.json"

# One name per program. The archive root holds only kaarne-named programs (checked below).
case "$ARCHIVE" in
    *.tar.gz|*.tgz)
        KIND=tar
        REQUIRED="kaarne
kaarne-index
kaarne-agent-host
service/systemd/kaarned.service
service/systemd/kaarne-model-host.service
$COMMON_REQUIRED" ;;
    *.zip)
        KIND=zip
        REQUIRED="kaarne.exe
kaarne-index.exe
kaarne-interrupt-helper.exe
kaarne-agent-host.exe
service/README.md
$COMMON_REQUIRED" ;;
    *) echo "verify-package: unsupported archive type (want .tar.gz or .zip): $ARCHIVE" >&2; exit 1 ;;
esac

TMP="$(mktemp -d "${TMPDIR:-/tmp}/kaarne-verify.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT INT TERM

# The tarball nests everything under kaarne-<version>-<os>-<arch>/ (install.sh
# extracts with --strip-components=1); the zip is flat.
if [ "$KIND" = tar ]; then
    tar -xzf "$ARCHIVE" -C "$TMP" --strip-components=1
else
    # unzip exits 1 for warnings (e.g. an old archive with backslash entry
    # names); the file checks below then name what is wrong. Real errors are 2+.
    rc=0
    unzip -q "$ARCHIVE" -d "$TMP" || rc=$?
    if [ "$rc" -gt 1 ]; then echo "verify-package: cannot extract $ARCHIVE (unzip exit $rc)" >&2; exit 1; fi
fi

if command -v sha256sum >/dev/null 2>&1; then
    hash_file() { sha256sum "$1" | cut -d' ' -f1; }
else
    hash_file() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

PROBLEMS="$TMP.problems"
: > "$PROBLEMS"
trap 'rm -rf "$TMP" "$PROBLEMS"' EXIT INT TERM

printf '%s\n' "$REQUIRED" | while IFS= read -r req; do
    [ -f "$TMP/$req" ] || echo "missing required file: $req" >> "$PROBLEMS"
done

# One name per program. The archive root holds the kaarne programs (kaarne, kaarne-<x>, with or
# without .exe), runtime DLLs, VERSION, MANIFEST.json and INSTALL.md, and nothing else: a program under any other name (an
# older product name included) fails the archive. hooks/ and the other folders are not the root.
find "$TMP" -mindepth 1 -maxdepth 1 ! -type d | while IFS= read -r entry; do
    name=${entry##*/}
    case "$name" in
        kaarne|kaarne.exe|kaarne-*|*.dll|VERSION|MANIFEST.json|INSTALL.md) ;;
        *) echo "unexpected file at the package root: $name (every program is kaarne-named; one name per program since N9)" >> "$PROBLEMS" ;;
    esac
done

if [ -f "$TMP/MANIFEST.json" ]; then
    # One entry per line in the shape package-release writes:
    #   {"path": "...", "sha256": "...", "size": N}
    # Emitted as "<sha> <path>": the sha has no spaces, so the path is
    # everything after the first space (a path may itself contain spaces, e.g.
    # profiles/Senior Implementer.json). Split with parameter expansion, not
    # read's word splitting, so internal and trailing spaces survive.
    sed -n 's/^ *{"path": "\(.*\)", "sha256": "\([0-9a-f]*\)", "size": [0-9]*}.*$/\2 \1/p' "$TMP/MANIFEST.json" \
        | while IFS= read -r entry; do
            want="${entry%% *}"
            rel="${entry#* }"
            if [ ! -f "$TMP/$rel" ]; then
                echo "manifest lists $rel but the archive does not contain it" >> "$PROBLEMS"
            elif [ "$(hash_file "$TMP/$rel")" != "$want" ]; then
                echo "sha256 mismatch for $rel: manifest $want, archive $(hash_file "$TMP/$rel")" >> "$PROBLEMS"
            fi
        done
    ( cd "$TMP" && find . -type f ! -name MANIFEST.json | sed 's|^\./||' ) | while IFS= read -r rel; do
        grep -qF "\"path\": \"$rel\"" "$TMP/MANIFEST.json" || echo "archive file not listed in manifest: $rel" >> "$PROBLEMS"
    done
fi

# ---- CR in a Linux package's text files -----------------------------------
# A .tar.gz is LF everywhere: a script whose shebang line ends in CR (`python3\r`) cannot be executed, and CR in INSTALL.md, the
# profiles, briefs, charts or web/ is what an export from a core.autocrlf=true Windows checkout leaves. Fails naming each file
# that (a) starts with "#!" and holds a CR anywhere, or (b) is a text file by extension and holds one. Binaries are not read
# beyond their first two bytes. Not run on a .zip: the Windows package carries the Windows checkout's line endings.
check_no_cr() {
    ( cd "$TMP" && find . -type f | sed 's|^\./||' | LC_ALL=C sort ) | while IFS= read -r rel; do
        f="$TMP/$rel"
        why=""
        if [ "$(head -c 2 "$f")" = "#!" ]; then
            why="starts with a #! line"
        else
            case "$rel" in
                *.md|*.json|*.txt|*.example|*.rules|*.py|*.sh|*.ps1|*.service|*.html|*.js|*.mjs|*.css|*.svg|*.map) why="is a text file" ;;
            esac
        fi
        [ -n "$why" ] || continue
        crs="$(tr -cd '\r' < "$f" | wc -c | tr -d ' ')" # tr, not grep: Git for Windows' grep cannot match a CR
        if [ "$crs" -gt 0 ]; then
            echo "$rel $why and contains CR ($crs CR bytes): a Linux package must have LF line endings (export the source with scripts/export-source.sh)" >> "$PROBLEMS"
        fi
    done
}
if [ "$KIND" = tar ]; then
    check_no_cr
fi

# ---- INSTALL.md is the Linux guide ----------------------------------------
# A Linux package ships docs/install-linux.md as INSTALL.md; docs/install.md is the Windows PowerShell guide and must not be what a
# Linux reader gets. Checked by its title line: "# Installing kaarne <version> on Linux (...)". A .zip carries the Windows guide.
if [ "$KIND" = tar ]; then
    if [ ! -f "$TMP/INSTALL.md" ]; then
        echo "missing required file: INSTALL.md" >> "$PROBLEMS"
    elif ! head -n 1 "$TMP/INSTALL.md" | tr -d '\r' | grep -Eq '^# Installing kaarne [^ ]+ on Linux( |$)'; then
        echo "INSTALL.md is not the Linux install guide (its first line must read '# Installing kaarne <version> on Linux ...'; a Linux package ships docs/install-linux.md, not the Windows docs/install.md)" >> "$PROBLEMS"
    fi
fi

# ---- PE import tables (a .zip's binaries) ------------------------------------
# <file> <offset> <bytes>: the little-endian unsigned number there; fails past the end of the file.
pe_uint() {
    od -An -v -tu1 -j "$2" -N "$3" "$1" | awk -v want="$3" '
        BEGIN { m = 1 } { for (i = 1; i <= NF; i++) { v += $i * m; m *= 256; n++ } }
        END { if (n != want) exit 1; printf "%.0f\n", v }'
}
# <rva>: its file offset, from $PE_SECTIONS ("<va> <raw size> <raw offset>" lines); fails when it is in no section.
pe_rva_to_offset() {
    printf '%s' "$PE_SECTIONS" | awk -v rva="$1" '
        rva >= $1 && rva < $1 + $2 { printf "%.0f\n", rva - $1 + $3; found = 1; exit }
        END { if (!found) exit 1 }'
}
# <file> <rva>: the printable ASCII DLL name there; fails when empty, unprintable or unterminated.
pe_dll_name() {
    name_at="$(pe_rva_to_offset "$2")" || return 1
    od -An -v -tu1 -j "$name_at" -N 260 "$1" | awk '
        { for (i = 1; i <= NF && !done; i++) { if ($i == 0) done = 1; else if ($i < 33 || $i > 126) exit 1; else s = s sprintf("%c", $i) } }
        END { if (!done || s == "") exit 1; print s }'
}
# <file> <data directory array offset> <array length> <index> <descriptor size> <name field offset>: one DLL name per
# line from a table whose descriptors end at a zero name (IMAGE_IMPORT_DESCRIPTOR 20/+12, IMAGE_DELAYLOAD_DESCRIPTOR 32/+4).
pe_table_names() {
    [ "$4" -lt "$3" ] || return 0
    tbl_rva="$(pe_uint "$1" $(($2 + 8 * $4)) 4)" || return 1
    [ "$tbl_rva" -ne 0 ] || return 0
    tbl_at="$(pe_rva_to_offset "$tbl_rva")" || return 1
    while :; do
        name_rva="$(pe_uint "$1" $((tbl_at + $6)) 4)" || return 1
        [ "$name_rva" -ne 0 ] || return 0
        pe_dll_name "$1" "$name_rva" || return 1
        tbl_at=$((tbl_at + $5))
    done
}
# <file>: every DLL name in its import and delay-import tables, one per line; fails on anything malformed.
pe_imports() {
    [ "$(pe_uint "$1" 0 2)" = 23117 ] || return 1 # "MZ"
    pe_at="$(pe_uint "$1" 60 4)" || return 1
    [ "$(pe_uint "$1" "$pe_at" 4)" = 17744 ] || return 1 # "PE" and two zero bytes
    pe_sections="$(pe_uint "$1" $((pe_at + 6)) 2)" || return 1
    pe_opt_size="$(pe_uint "$1" $((pe_at + 20)) 2)" || return 1
    pe_opt=$((pe_at + 24))
    case "$(pe_uint "$1" "$pe_opt" 2)" in
        267) pe_count_at=$((pe_opt + 92)) ;;  # PE32
        523) pe_count_at=$((pe_opt + 108)) ;; # PE32+
        *) return 1 ;;
    esac
    pe_dirs="$(pe_uint "$1" "$pe_count_at" 4)" || return 1
    PE_SECTIONS=""
    sec=0
    while [ "$sec" -lt "$pe_sections" ]; do
        sec_at=$((pe_opt + pe_opt_size + 40 * sec))
        sec_va="$(pe_uint "$1" $((sec_at + 12)) 4)" || return 1
        sec_raw="$(pe_uint "$1" $((sec_at + 16)) 4)" || return 1
        sec_off="$(pe_uint "$1" $((sec_at + 20)) 4)" || return 1
        PE_SECTIONS="$PE_SECTIONS$sec_va $sec_raw $sec_off
"
        sec=$((sec + 1))
    done
    pe_table_names "$1" $((pe_count_at + 4)) "$pe_dirs" 1 20 12 || return 1
    pe_table_names "$1" $((pe_count_at + 4)) "$pe_dirs" 13 32 4 || return 1
}
# Appends to $PROBLEMS one line per Visual C++ runtime import no file beside the binary satisfies, and prints what each
# binary does import. The digits keep out msvcrt.dll and msvcp_win.dll: Windows' own, like ucrtbase.dll and api-ms-win-crt-*.
check_runtime_imports() {
    ( cd "$TMP" && find . -type f \( -iname '*.exe' -o -iname '*.dll' \) | sed 's|^\./||' | LC_ALL=C sort ) | while IFS= read -r rel; do
        if ! imports="$(pe_imports "$TMP/$rel")"; then
            echo "$rel is not a readable PE image" >> "$PROBLEMS"
            continue
        fi
        echo "verify-package: $rel imports: $(printf '%s\n' "$imports" | tr '\n' ' ')"
        printf '%s\n' "$imports" | while IFS= read -r dll; do
            case "$(printf '%s' "$dll" | tr 'A-Z' 'a-z')" in
                vcruntime*|msvcp[0-9]*|msvcr[0-9]*|vcomp[0-9]*|vccorlib*|concrt*|ucrtbased*)
                    if [ -z "$(find "$(dirname "$TMP/$rel")" -maxdepth 1 -type f -iname "$dll")" ]; then
                        echo "$rel imports $dll, a Visual C++ runtime DLL the package does not ship beside it: it exits 0xC0000135 on a machine without the VC++ redistributable" >> "$PROBLEMS"
                    fi ;;
            esac
        done
    done
}
if [ "$KIND" = zip ]; then
    check_runtime_imports
fi

# ---- --version of every packaged binary ---------------------------------------
# Adds to $PROBLEMS one line per binary that does not exit 0 with the VERSION file's string.
check_version_flag() {
    if [ ! -f "$TMP/VERSION" ]; then
        echo "VERSION file missing: the --version output has nothing to be compared with" >> "$PROBLEMS"
        return
    fi
    want="$(head -n 1 "$TMP/VERSION" | tr -d '\r' | sed 's/[[:space:]]*$//')"
    printf '%s\n' "$REQUIRED" | while IFS= read -r req; do
        case "$req" in
            kaarne|kaarne-index|kaarne-agent-host|kaarne-interrupt-helper|*.exe) ;;
            *) continue ;;
        esac
        [ -f "$TMP/$req" ] || continue
        chmod +x "$TMP/$req" 2>/dev/null || true
        rc=0
        out="$("$TMP/$req" --version </dev/null 2>"$TMP/version.err")" || rc=$?
        out="$(printf '%s' "$out" | tr -d '\r' | head -n 1)"
        echo "verify-package: $req --version -> exit $rc, '$out'"
        got="$out"
        case "$req" in
            kaarne|kaarne.exe) got="$(printf '%s' "$out" | awk '{print $2}')" ;;
        esac
        if [ "$rc" -ne 0 ]; then
            echo "$req --version exited $rc (stdout '$out', stderr '$(head -c 200 "$TMP/version.err" | tr '\n' ' ')'), expected 0" >> "$PROBLEMS"
        elif [ "$got" != "$want" ]; then
            echo "$req --version printed '$out', expected the VERSION file's '$want'" >> "$PROBLEMS"
        fi
    done
}
if [ "${KAARNE_VERIFY_SKIP_VERSION_SMOKE:-0}" != 1 ]; then
    if [ "$KIND" = tar ]; then
        check_version_flag
    else
        case "$(uname -s 2>/dev/null)" in
            MINGW*|MSYS*|CYGWIN*) check_version_flag ;;
            *) echo "verify-package: --version smoke skipped: the packaged .exe files do not run on this host" ;;
        esac
    fi
fi

if [ -s "$PROBLEMS" ]; then
    echo "verify-package: FAIL $ARCHIVE" >&2
    sed 's/^/  - /' "$PROBLEMS" >&2
    exit 1
fi
echo "verify-package: PASS $ARCHIVE ($(cd "$TMP" && find . -type f | wc -l | tr -d ' ') files, manifest hashes match)"
