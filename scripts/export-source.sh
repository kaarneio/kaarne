#!/usr/bin/env sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Exports a git ref as a tar for building a Linux package somewhere that is not this checkout (a WSL copy of a Windows
# worktree, a VM). usage: scripts/export-source.sh <ref> <out.tar>
#
# `git archive` applies the end-of-line conversion of the repo it runs in. On Windows, core.autocrlf=true (Git for Windows'
# system default) turns every text file .gitattributes does not pin to CRLF in the tar, so a package built from it shipped
# `#!/usr/bin/env python3\r` hooks and CRLF profiles/briefs/INSTALL.md/web. The tracked blobs are LF; this exports them
# as they are. package-release.sh strips CR from what it ships and verify-package.sh fails on any that is left.
set -eu
if [ $# -ne 2 ]; then
    echo "usage: $0 <ref> <out.tar>" >&2
    exit 1
fi
git -c core.autocrlf=false -c core.eol=lf archive --format=tar -o "$2" "$1"
