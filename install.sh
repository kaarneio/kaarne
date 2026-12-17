#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne bootstrap installer (Linux) — the `curl | sh` one-liner, matching
# the Ollama installer's general shape, not copied verbatim:
#
#     curl -fsSL https://raw.githubusercontent.com/kaarneio/kaarne/main/install.sh | sh
#
# Deliberately thin: download,
# verify, unpack, add to PATH, exec `kaarne setup`. No state detection, no
# questions — that intelligence lives in the wizard subcommand itself
# (`kaarne setup`), not here.
#
# VERIFY, PRECISELY: this checks the downloaded archive's SHA-256 against
# the .sha256 file package-release.sh published alongside it (via
# sha256sum -c / shasum -a 256 -c, whichever this system has). That is
# integrity only — it catches a truncated/corrupted download or an
# accidentally-mismatched pair of files. It is NOT a cryptographic
# signature: whoever can replace the .tar.gz on the server can replace the
# .sha256 next to it just as easily, so this does not protect against a
# compromised release host or a malicious mirror. Real authenticity (a
# detached signature checked against a pinned key) is unbuilt — flagged
# here rather than silently implied.
#
# Configuration is via environment variables (piped `sh` scripts can't
# take flags the usual way without extra ceremony) — set these before
# piping if you need to override anything:
#   KAARNE_VERSION     version to install, e.g. "1.4.0-beta" — the release
#                        tag, no leading "v" (default: "latest")
#   KAARNE_BASE_URL     override the release download URL prefix — the
#                        override point for testing against a local
#                        file:// or http://localhost fixture instead of a
#                        real GitHub release
#   KAARNE_SOURCE        same as --source (a local archive or directory)
#   KAARNE_INSTALL_DIR  install root (default: $HOME/.kaarne)
#   KAARNE_ARCH          override detected arch ("x64"/"arm64")
#   KAARNE_SKIP_PATH     "1" to leave the shell rc file alone (used by the
#                         self-test, scripts/selftest-install.sh)
#   KAARNE_SKIP_SETUP    "1" to stop after PATH setup, skip exec'ing
#                         `kaarne setup` (used by this script's own test,
#                         and useful for anyone who wants the files
#                         without the wizard prompting immediately)
#
# LOCAL SOURCE (no network, no token): --source <path> (or KAARNE_SOURCE;
# `curl ... | sh -s -- --source <path>` passes it through a pipe) installs
# from a release archive (kaarne-<version>-linux-<arch>.tar.gz, or a .zip) or
# from an already-unpacked package directory instead of downloading. If
# <archive>.sha256 sits beside the archive it is verified; otherwise the local
# file is trusted as-is. The version directory is named by KAARNE_VERSION if
# set, else by the VERSION file the package carries, else by the archive's
# file name.
#
# Tags are the bare version string (1.4.0-beta, no leading "v"), so the
# download URL composed here is
# releases/download/<tag>/kaarne-<tag>-linux-<arch>.tar.gz.
#
# KAARNE_DRY_RUN=1 prints the artifact names and binary this run would use, and stops before anything is downloaded or written.
set -eu

source_path="${KAARNE_SOURCE:-}"
while [ $# -gt 0 ]; do
    case "$1" in
        --source) [ $# -ge 2 ] || { echo "error: --source needs a path" >&2; exit 1; }; source_path="$2"; shift 2 ;;
        --source=*) source_path="${1#--source=}"; shift ;;
        -h|--help) echo "usage: install.sh [--source <archive-or-directory>]"; exit 0 ;;
        *) echo "error: unknown argument: $1 (usage: install.sh [--source <archive-or-directory>])" >&2; exit 1 ;;
    esac
done

status() { echo "==> $*"; }
die() { echo "error: $*" >&2; exit 1; }

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "required command not found: $1"
}

# ---- os/arch -----------------------------------------------------------
uname_s=$(uname -s)
case "$uname_s" in
    Linux) ;;
    *) die "this installer only supports Linux today (found: $uname_s). Windows: use install.ps1." ;;
esac

if [ "${KAARNE_ARCH:-}" != "" ]; then
    arch="$KAARNE_ARCH"
else
    uname_m=$(uname -m)
    case "$uname_m" in
        x86_64|amd64) arch="x64" ;;
        aarch64|arm64) arch="arm64" ;;
        *) arch="$uname_m" ;;
    esac
fi

need_cmd tar
[ -n "$source_path" ] || need_cmd curl

# ---- configuration ---------------------------------------------------------
version="${KAARNE_VERSION:-latest}"
# The default root is the brand directory, the one the binary resolves as its data root. A root named by
# KAARNE_INSTALL_DIR is used as named.
if [ -n "${KAARNE_INSTALL_DIR:-}" ]; then
    install_dir="$KAARNE_INSTALL_DIR"
else
    install_dir="$HOME/.kaarne"
fi
base_url="${KAARNE_BASE_URL:-https://github.com/kaarneio/kaarne/releases/download}"
base_url="${base_url%/}"

# A local source never talks to the network; its version is read from the
# package below unless KAARNE_VERSION names it.
if [ -n "$source_path" ]; then
    [ -e "$source_path" ] || die "--source not found: $source_path"
    [ "$version" != "latest" ] || version=""
elif [ "$version" = "latest" ] && [ "${KAARNE_DRY_RUN:-0}" != "1" ]; then
    status "Resolving latest release..."
    api="https://api.github.com/repos/kaarneio/kaarne/releases/latest"
    tag=$(curl -fsSL -H "User-Agent: kaarne-install.sh" "$api" | grep -m1 '"tag_name"' | sed -E 's/.*"tag_name": *"([^"]+)".*/\1/')
    [ -n "$tag" ] || die "could not resolve the latest release from $api. Set KAARNE_VERSION explicitly to skip this lookup."
    version="${tag#v}"
fi

# Tags are the bare version (1.4.0-beta): the composed URL carries no "v".
artifact_name=""
tar_url=""
if [ -z "$source_path" ]; then
    artifact_name="kaarne-${version}-linux-${arch}"
    if [ -n "${KAARNE_BASE_URL:-}" ]; then
        tar_url="$base_url/$artifact_name.tar.gz"
    else
        tar_url="$base_url/$version/$artifact_name.tar.gz"
    fi
    sha_url="$tar_url.sha256"
    if [ "${KAARNE_DRY_RUN:-0}" = "1" ]; then
        status "Dry run: would download $tar_url"
        status "Dry run: would install binary kaarne under $install_dir/versions/$version"
        exit 0
    fi
    status "Installing kaarne $version ($arch) into $install_dir"
else
    status "Installing kaarne from local source $source_path into $install_dir"
fi

# ---- obtain + verify the package -----------------------------------------
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/kaarne-install.XXXXXX")
# Capture $? *before* rm -rf runs and re-exit with it explicitly — dash
# (this script's #!/bin/sh on Debian/Ubuntu) replaces the shell's final
# exit status with the trap's own last command status otherwise, so a
# `die` from anywhere above (e.g. a checksum mismatch) would report exit
# 0 to `curl | sh` despite aborting the install. bash preserves the
# original code here; dash does not.
cleanup() {
    rc=$?
    rm -rf "$tmp_dir"
    exit "$rc"
}
trap cleanup EXIT INT TERM

# ---- verify the installed binary -------------------------------------------
# INSTALLER-VERIFIES-BINARY: an install is only reported as done once the binary we just installed has actually run.
# verify_installed_binary <binary> <expected-version>: dies (with the reason) unless `<binary> --version` exits 0 and
# prints <expected-version> as a whole word; prints the first line it printed. <expected-version> comes from the
# package's VERSION file, so a binary that starts but is the wrong build is refused too. Written to be called again
# by any later step that needs to re-check an install.
verify_installed_binary() {
    vb_bin="$1"
    vb_expected="$2"
    vb_out="$tmp_dir/verify.out"
    vb_err="$tmp_dir/verify.err"
    status "Verifying the installed binary: $vb_bin --version"
    vb_rc=0
    if command -v timeout >/dev/null 2>&1; then
        timeout 30 "$vb_bin" --version >"$vb_out" 2>"$vb_err" </dev/null || vb_rc=$?
    else
        "$vb_bin" --version >"$vb_out" 2>"$vb_err" </dev/null || vb_rc=$?
    fi
    if [ "$vb_rc" -ne 0 ]; then
        vb_stderr=$(head -n 3 "$vb_err" 2>/dev/null | sed 's/^/    /')
        case "$vb_rc" in
            124) die "kaarne was unpacked but '$vb_bin --version' did not exit within 30 seconds (killed). The install is NOT usable. Nothing was marked installed." ;;
            126) die "kaarne was unpacked but its binary cannot be executed (exit 126): $vb_bin${vb_stderr:+
$vb_stderr}
The install is NOT usable. Nothing was marked installed." ;;
            127) die "kaarne was unpacked but its binary will not start (exit 127): the binary or a shared library it needs is missing - see the README requirements.${vb_stderr:+
$vb_stderr}
  binary: $vb_bin
The install is NOT usable. Nothing was marked installed." ;;
            *) die "kaarne was unpacked but '$vb_bin --version' failed with exit code $vb_rc.${vb_stderr:+
$vb_stderr}
The install is NOT usable. Nothing was marked installed." ;;
        esac
    fi
    vb_first=$(grep -m1 '[^[:space:]]' "$vb_out" 2>/dev/null || true)
    vb_words=$(printf '%s\n' "$vb_first" | tr '(),' '   ')
    case " $vb_words " in
        *" $vb_expected "*) [ -n "$vb_expected" ] || die "no expected version to verify '$vb_bin' against" ;;
        *) die "kaarne was unpacked but '$vb_bin --version' does not report version '$vb_expected' (the package's VERSION).
  it printed: $vb_first
The install is NOT usable. Nothing was marked installed." ;;
    esac
    status "Verified: $vb_first"
}

unpack_dir="$tmp_dir/unpacked"
mkdir -p "$unpack_dir"

# verify_checksum <archive> <sha-file>: integrity only (see header comment).
verify_checksum() {
    status "Verifying checksum"
    (
        cd "$(dirname "$1")"
        # The .sha256 names the archive by bare file name; check it from the
        # archive's own directory, against a copy named as the archive.
        want=$(cut -d' ' -f1 < "$2")
        if command -v sha256sum >/dev/null 2>&1; then
            have=$(sha256sum "$(basename "$1")" | cut -d' ' -f1)
        elif command -v shasum >/dev/null 2>&1; then
            have=$(shasum -a 256 "$(basename "$1")" | cut -d' ' -f1)
        else
            die "neither sha256sum nor shasum found; cannot verify the archive"
        fi
        [ -n "$want" ] && [ "$want" = "$have" ]
    ) || die "checksum verification failed for $(basename "$1") — the archive is corrupt or was tampered with. Not installing."
    status "Checksum OK"
}

# unpack_archive <archive>: tarballs nest everything under one top directory
# (package-release.sh); zips are flat.
unpack_archive() {
    case "$1" in
        *.tar.gz|*.tgz) tar -xzf "$1" -C "$unpack_dir" --strip-components=1 ;;
        *.zip) need_cmd unzip; unzip -q -o "$1" -d "$unpack_dir" ;;
        *) die "unsupported --source archive type (want .tar.gz, .tgz or .zip): $1" ;;
    esac
}

if [ -z "$source_path" ]; then
    tar_path="$tmp_dir/$artifact_name.tar.gz"
    sha_path="$tmp_dir/$artifact_name.tar.gz.sha256"

    status "Downloading $tar_url"
    curl -fsSL "$tar_url" -o "$tar_path"

    status "Downloading $sha_url"
    curl -fsSL "$sha_url" -o "$sha_path"

    verify_checksum "$tar_path" "$sha_path"
    unpack_archive "$tar_path"
elif [ -f "$source_path" ]; then
    # Local archive. A <archive>.sha256 beside it is honoured; none = trusted as-is.
    if [ -f "$source_path.sha256" ]; then
        verify_checksum "$source_path" "$source_path.sha256"
    else
        status "No $(basename "$source_path").sha256 beside the local archive — installing it unverified"
    fi
    status "Unpacking $source_path"
    unpack_archive "$source_path"
else
    # Local directory: an unpacked package (kaarne at its root), or a directory holding exactly one such package.
    root="$source_path"
    if [ ! -f "$root/kaarne" ]; then
        found=""
        count=0
        for d in "$root"/*/; do
            if [ -f "${d}kaarne" ]; then found="${d%/}"; count=$((count + 1)); fi
        done
        [ "$count" -eq 1 ] || die "--source directory $source_path has no kaarne (and not exactly one package directory inside it)"
        root="$found"
    fi
    status "Copying $root"
    cp -R "$root"/. "$unpack_dir"/
fi

[ -f "$unpack_dir/kaarne" ] || die "the package did not contain kaarne at its root"

# Local source: name the version dir by KAARNE_VERSION, else the package's own
# VERSION file, else the archive's file name (kaarne-<ver>-linux-<arch>.*).
if [ -z "$version" ]; then
    if [ -f "$unpack_dir/VERSION" ]; then
        version=$(head -n 1 "$unpack_dir/VERSION" | tr -d '\r ')
    else
        version=$(basename "$source_path" | sed -nE 's/^kaarne-(.+)-linux-[^-]+\.(tar\.gz|tgz|zip)$/\1/p')
    fi
    case "$version" in
        ""|*[!0-9A-Za-z._+-]*|[!0-9A-Za-z]*) die "could not determine the package version (no usable VERSION file); set KAARNE_VERSION" ;;
    esac
fi

# ---- install -------------------------------------------------------------
version_dir="$install_dir/versions/$version"
rm -rf "$version_dir"
mkdir -p "$version_dir"
status "Installing into $version_dir"
cp -R "$unpack_dir"/. "$version_dir"/

# ---- point "current" at this version -------------------------------------
current_dir="$install_dir/current"
ln -sfn "$version_dir" "$current_dir"

# ---- run what we installed (exit status + version), through the PATH entry ------
# $current_dir is the one directory the rc file gets below, so this runs what a new shell will run, and the rc file is
# written only once that has worked. (install.ps1 also checks the entry's real path, for the MSIX redirection of
# %LOCALAPPDATA%; Linux has no such thing, so the run is the whole check here.)
# The binary is built as `kaarne` (CMakeLists.txt's add_executable target name). Nothing below says "Installed" unless
# it started and reported this package's version.
kaarne_bin="$current_dir/kaarne"
[ -x "$kaarne_bin" ] || die "unpacked archive did not contain an executable kaarne at $kaarne_bin"
expected_version="$version"
if [ -f "$unpack_dir/VERSION" ]; then expected_version=$(head -n 1 "$unpack_dir/VERSION" | tr -d '\r '); fi
verify_installed_binary "$kaarne_bin" "$expected_version"

# ---- PATH ----------------------------------------------------------------
add_path_line="export PATH=\"$current_dir:\$PATH\""
rc_file=""
case "${SHELL:-}" in
    */zsh) rc_file="$HOME/.zshrc" ;;
    */bash) rc_file="$HOME/.bashrc" ;;
    *) rc_file="$HOME/.profile" ;;
esac

if [ "${KAARNE_SKIP_PATH:-0}" = "1" ]; then
    status "KAARNE_SKIP_PATH=1 set — leaving $rc_file alone"
elif [ -f "$rc_file" ] && grep -qF "$current_dir" "$rc_file" 2>/dev/null; then
    status "$current_dir already referenced in $rc_file"
else
    status "Adding $current_dir to PATH via $rc_file"
    {
        echo ""
        echo "# Added by kaarne's install.sh"
        echo "$add_path_line"
    } >> "$rc_file"
fi
# Make it usable in *this* shell too, without requiring a new one.
PATH="$current_dir:$PATH"
export PATH

status "Installed kaarne $version to $current_dir"
status "Open a new shell (or 'source $rc_file') for PATH to pick it up there."

if [ "${KAARNE_SKIP_SETUP:-0}" = "1" ]; then
    status "KAARNE_SKIP_SETUP=1 set — skipping 'kaarne setup'. Run it yourself with: $current_dir/kaarne setup"
    exit 0
fi

# ---- hand off to the wizard -----------------------------------------------
# Everything past this point is `kaarne setup`'s job, not this script's (no logic beyond delivery) -
# except that its exit status is this installer's exit status. A function, called as the very last line, so that under
# `curl | sh` the shell has parsed everything it will run before the wizard starts reading the same stdin.
run_setup() {
    status "Launching kaarne setup"
    setup_rc=0
    "$kaarne_bin" setup || setup_rc=$?
    if [ "$setup_rc" -ne 0 ]; then
        echo "error: '$kaarne_bin setup' failed with exit status $setup_rc. kaarne is unpacked under $current_dir but setup did not complete; fix the cause shown above and run it again: $kaarne_bin setup" >&2
    fi
    exit "$setup_rc"
}
run_setup
