#!/usr/bin/env sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Builds a kaarne Linux release artifact:
# kaarne-<version>-linux-<arch>.tar.gz plus a matching .sha256 checksum
# file, next to it under dist/.
#
# Packaging shape: binaries + web/ + the
# service unit templates, tarred, named kaarne-<version>-<os>-<arch>.
# This is the Linux counterpart to package-release.ps1.
# The version is the FULL release string (e.g. 1.4.0-beta: project() VERSION
# plus the KAARNE_VERSION_PRERELEASE default in CMakeLists.txt), never
# hardcoded here; it names the archive and is written to VERSION and
# MANIFEST.json. If BUILD_DIR holds a configured tree, its generated
# kaarne/Version.hpp must carry that same string (configured with
# -DKAARNE_RELEASE_BUILD=ON, which this script does when it builds);
# KAARNE_PKG_ALLOW_VERSION_MISMATCH=1 overrides for a deliberate dev package.
#
# The archive carries kaarne, kaarne-index, kaarne-agent-host (the per-session agent host;
# the POSIX unix-socket variant; kaarne resolves it as a sibling), web/, hooks/, profiles/, briefs/, charts/, codex/config.toml.example, codex/rules/kaarne-guard.rules, INSTALL.md, service/, VERSION and
# MANIFEST.json (artifact name, version, every other file with its sha256).
# scripts/verify-package.sh checks an archive against that
# list — its required list must match what is staged here. There is no
# kaarne-interrupt-helper on Linux: session interrupts there are POSIX
# signals, not the Windows console-attachment helper. No desktop shell.
#
# Normal use is to build through kaarne's `build` tool (shared cache) and run
# this with KAARNE_PKG_SKIP_BUILD=1 KAARNE_PKG_BUILD_DIR=<that build tree>.
# Without it the script builds Release with ENABLE_TESTING=OFF into its OWN
# private tree (build-release by default), which bypasses the shared cache.
# Same cmake -G Ninja invocation the Dockerfile's builder stage already uses.
set -eu

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

BUILD_DIR="${KAARNE_PKG_BUILD_DIR:-build-release}"
OUT_DIR="${KAARNE_PKG_OUT_DIR:-dist}"
CONFIG="${KAARNE_PKG_CONFIG:-Release}"
SKIP_BUILD="${KAARNE_PKG_SKIP_BUILD:-0}"
ALLOW_VERSION_MISMATCH="${KAARNE_PKG_ALLOW_VERSION_MISMATCH:-0}"
# CMakeLists.txt to read the version from (the self-test passes a fixture).
CMAKELISTS="${KAARNE_PKG_CMAKELISTS:-CMakeLists.txt}"

# ---- version ---------------------------------------------------------------
# Read straight from CMakeLists.txt, same reasoning as package-release.ps1:
# project() VERSION plus the KAARNE_VERSION_PRERELEASE default, composed the
# way CMake composes a release build ("1.4.0-beta"; an empty pre-release
# means just "1.4.0"). No configured build tree is needed just to name the
# artifact; the tree's own header is cross-checked after the build step.
VERSION=$(grep -Eo 'project\(kaarne[[:space:]]+VERSION[[:space:]]+[0-9]+\.[0-9]+\.[0-9]+' "$CMAKELISTS" \
    | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' || true)
if [ -z "$VERSION" ]; then
    echo "Could not find project(kaarne VERSION x.y.z ...) in $CMAKELISTS" >&2
    exit 1
fi
PRERELEASE=$(grep -Eo 'set\(KAARNE_VERSION_PRERELEASE[[:space:]]+"[^"]+"' "$CMAKELISTS" | head -n 1 | sed -E 's/.*"([^"]*)"$/\1/' || true)
if [ -n "$PRERELEASE" ]; then VERSION="$VERSION-$PRERELEASE"; fi

# ---- os/arch -----------------------------------------------------------
UNAME_S=$(uname -s)
case "$UNAME_S" in
    Linux) OS="linux" ;;
    Darwin) OS="macos" ;;
    *) echo "Unsupported OS for this script: $UNAME_S (only Linux is a built/tested target today)" >&2; exit 1 ;;
esac

UNAME_M=$(uname -m)
case "$UNAME_M" in
    x86_64|amd64) ARCH="x64" ;;
    aarch64|arm64) ARCH="arm64" ;;
    *) ARCH="$UNAME_M" ;;
esac

ARTIFACT_NAME="kaarne-${VERSION}-${OS}-${ARCH}"
echo "==> Packaging ${ARTIFACT_NAME}"

# ---- build -------------------------------------------------------------
if [ "$SKIP_BUILD" != "1" ]; then
    echo "==> Configuring ${BUILD_DIR} (${CONFIG}, ENABLE_TESTING=OFF, KAARNE_RELEASE_BUILD=ON)"
    cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE="$CONFIG" -DENABLE_TESTING=OFF -DKAARNE_RELEASE_BUILD=ON -DKAARNE_ENABLE_DEBUG_TOOLS=OFF
    echo "==> Building kaarne kaarne-index kaarne-agent-host"
    cmake --build "$BUILD_DIR" --target kaarne kaarne-index kaarne-agent-host
else
    echo "==> KAARNE_PKG_SKIP_BUILD=1: reusing existing ${BUILD_DIR}"
fi

KAARNE_BIN="$BUILD_DIR/kaarne"
INDEX_BIN="$BUILD_DIR/kaarne-index"
AGENT_HOST_BIN="$BUILD_DIR/kaarne-agent-host"
for f in "$KAARNE_BIN" "$INDEX_BIN" "$AGENT_HOST_BIN"; do
    if [ ! -f "$f" ]; then
        echo "Expected build output missing: $f (did the build actually produce it?)" >&2
        exit 1
    fi
done

# A configured tree carries the version its binaries report; the archive name
# must say the same thing. (A bare stub tree with no generated header, as the
# packaging self-test uses, has nothing to compare and is accepted.)
GENERATED_HEADER="$BUILD_DIR/generated/kaarne/Version.hpp"
if [ -f "$GENERATED_HEADER" ]; then
    BUILT_VERSION=$(grep -Eo 'kVersion[[:space:]]*=[[:space:]]*"[^"]*"' "$GENERATED_HEADER" | head -n 1 | sed -E 's/.*"([^"]*)"$/\1/' || true)
    if [ -n "$BUILT_VERSION" ] && [ "$BUILT_VERSION" != "$VERSION" ]; then
        msg="$BUILD_DIR was built as version '$BUILT_VERSION' but this package is '$VERSION'. Configure with -DKAARNE_RELEASE_BUILD=ON (this script does so when it builds) or set KAARNE_PKG_ALLOW_VERSION_MISMATCH=1."
        if [ "$ALLOW_VERSION_MISMATCH" = "1" ]; then echo "warning: $msg" >&2; else echo "$msg" >&2; exit 1; fi
    fi
fi

# ---- stage ---------------------------------------------------------------
STAGE_ROOT="$OUT_DIR/$ARTIFACT_NAME"
rm -rf "$STAGE_ROOT"
mkdir -p "$STAGE_ROOT"

cp "$KAARNE_BIN" "$STAGE_ROOT/"
cp "$INDEX_BIN" "$STAGE_ROOT/"
# The per-session agent host: a sibling of kaarne; the socket variant builds on POSIX.
cp "$AGENT_HOST_BIN" "$STAGE_ROOT/"
# One name per program -- the old-name symlinks and the old-named archive are no longer made.

# Whole web/ tree, unpruned — same reasoning as package-release.ps1: it's
# mounted verbatim by HttpServer.cpp, and web/mock is not pruned from
# what ships.
cp -R "web" "$STAGE_ROOT/web"

# Service/unit templates. Linux artifact gets the
# systemd unit; the Windows notes live in package-release.ps1's own
# staging instead.
mkdir -p "$STAGE_ROOT/service/systemd"
cp "packaging/systemd/kaarned.service" "$STAGE_ROOT/service/systemd/"
cp "packaging/systemd/kaarne-model-host.service" "$STAGE_ROOT/service/systemd/"

# Guard hook scripts: shipped from the installed package so kaarne init
# registers `bash "<install dir>/hooks/<script>"` (KaarneInitHooks.cpp guard_hook_command) instead of the
# per-project ${CLAUDE_PROJECT_DIR}/packaging/hooks path. Whole directory: the .sh twins read their .py/.ps1
# siblings. cp -R keeps the 100755 mode bits. The hooks are kaarne-*.
cp -R "packaging/hooks" "$STAGE_ROOT/hooks"

# Shipped role profiles (+ roster.json, suggested-models.txt) and the generic worker/verifier briefs:
# `kaarne setup --seed-profiles/--seed-briefs` and `kaarne --import-profiles` read them from the installed package.
cp -R "packaging/profiles" "$STAGE_ROOT/profiles"
cp -R "packaging/briefs" "$STAGE_ROOT/briefs"

# Shipped org charts: engineering-v1.json and marketing-v1.json, importable files only.
# The install selects none of them; a user imports one (docs/org-chart.md) and picks it as the default if they want it.
cp -R "packaging/charts" "$STAGE_ROOT/charts"

# The agent-followable install instructions: a Linux package ships docs/install-linux.md as INSTALL.md at the package root
# (docs/install.md is the Windows PowerShell guide and ships in the Windows package, package-release.ps1).
cp "docs/install-linux.md" "$STAGE_ROOT/INSTALL.md"

# The Codex project-config template: INSTALL.md's Codex step merges it into <project>/.codex/config.toml.
mkdir -p "$STAGE_ROOT/codex"
cp "packaging/codex/config.toml.example" "$STAGE_ROOT/codex/config.toml.example"
# The Codex guard rules: not tracked under .codex in the repository; kaarne installs this file into <project>/.codex/rules/
# when it provisions a Codex worktree or scratch directory (src/kaarne/KaarneInitMcpJson.cpp, provision_codex_rules).
mkdir -p "$STAGE_ROOT/codex/rules"
cp "packaging/codex/rules/kaarne-guard.rules" "$STAGE_ROOT/codex/rules/kaarne-guard.rules"

# A Linux package has LF everywhere: a source tree exported on Windows with core.autocrlf=true carries CRLF in
# every text file .gitattributes does not pin, and `#!/usr/bin/env python3\r` cannot run. Export with scripts/export-source.sh to
# avoid it; this strips what is left from the staged TEXT files (by extension / shebang; binaries are never touched) so the package
# does not depend on how the source was copied. verify-package.sh fails on a CR that survives.
# (tr, not grep/sed, to see and drop a CR: Git for Windows' grep cannot match one.)
( cd "$STAGE_ROOT" && find . -type f \( -name '*.md' -o -name '*.json' -o -name '*.txt' -o -name '*.example' -o -name '*.rules' -o -name '*.py' -o -name '*.sh' \
    -o -name '*.ps1' -o -name '*.service' -o -name '*.html' -o -name '*.js' -o -name '*.mjs' -o -name '*.css' -o -name '*.svg' -o -name '*.map' -o -name '*.bat' \) ) \
    | while IFS= read -r rel; do
    if [ "$(tr -cd '\r' < "$STAGE_ROOT/$rel" | wc -c | tr -d ' ')" -gt 0 ]; then
        tr -d '\r' < "$STAGE_ROOT/$rel" > "$STAGE_ROOT/$rel.lf.tmp"
        cat "$STAGE_ROOT/$rel.lf.tmp" > "$STAGE_ROOT/$rel" # cat, not mv: keeps the file's mode bits
        rm -f "$STAGE_ROOT/$rel.lf.tmp"
    fi
done

# VERSION: the full version string, one line — written before the manifest so
# MANIFEST.json lists it like every other staged file.
printf '%s\n' "$VERSION" > "$STAGE_ROOT/VERSION"

# ---- manifest ------------------------------------------------------------
# MANIFEST.json: artifact name, version, and every other staged file with its
# sha256 + size (relative paths, byte-order sorted). verify-package.sh
# re-checks these against the archive.
if command -v sha256sum >/dev/null 2>&1; then
    hash_file() { sha256sum "$1" | cut -d' ' -f1; }
elif command -v shasum >/dev/null 2>&1; then
    hash_file() { shasum -a 256 "$1" | cut -d' ' -f1; }
else
    echo "Neither sha256sum nor shasum found; cannot write MANIFEST.json" >&2
    exit 1
fi
MANIFEST="$STAGE_ROOT/MANIFEST.json"
{
    printf '{
  "artifact": "%s",
  "version": "%s",
  "os": "%s",
  "arch": "%s",
  "files": ['         "$ARTIFACT_NAME" "$VERSION" "$OS" "$ARCH"
    first=1
    ( cd "$STAGE_ROOT" && find . -type f ! -name MANIFEST.json | sed 's|^\./||' | LC_ALL=C sort ) | while IFS= read -r rel; do
        if [ "$first" = "1" ]; then first=0; sep=""; else sep=","; fi
        printf '%s
    {"path": "%s", "sha256": "%s", "size": %s}'             "$sep" "$rel" "$(hash_file "$STAGE_ROOT/$rel")" "$(wc -c < "$STAGE_ROOT/$rel" | tr -d ' ')"
    done
    printf '
  ]
}
'
} > "$MANIFEST"

# ---- archive -------------------------------------------------------------
mkdir -p "$OUT_DIR"
TAR_PATH="$OUT_DIR/$ARTIFACT_NAME.tar.gz"
rm -f "$TAR_PATH"
tar -C "$OUT_DIR" -czf "$TAR_PATH" "$ARTIFACT_NAME"

# ---- checksum ------------------------------------------------------------
# SHA-256 of the archive only — integrity, not a signature. See
# install.sh's own header comment for what this does and does not protect
# against. sha256sum -c's own format ("<hex>  <filename>") is what we
# write, so install.sh can verify with the same tool unmodified.
if command -v sha256sum >/dev/null 2>&1; then
    ( cd "$OUT_DIR" && sha256sum "$ARTIFACT_NAME.tar.gz" > "$ARTIFACT_NAME.tar.gz.sha256" )
elif command -v shasum >/dev/null 2>&1; then
    ( cd "$OUT_DIR" && shasum -a 256 "$ARTIFACT_NAME.tar.gz" > "$ARTIFACT_NAME.tar.gz.sha256" )
else
    echo "Neither sha256sum nor shasum found; cannot write a checksum file" >&2
    exit 1
fi

echo "==> Built ${TAR_PATH}"
cat "$OUT_DIR/$ARTIFACT_NAME.tar.gz.sha256"
