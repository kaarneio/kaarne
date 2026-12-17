// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A C++ item's full gate ran on S_old;
// the primary tip then moved by web-only commits; the Verifier rebased the
// item to N and web-tested N. `build action=attest` (ToolsBuild.cpp) may
// then attest N with scope "full" -- the full gate on S_old stands for N's
// non-web tree -- ONLY when this check passes:
//
//   B_old = S_old's first parent (build_job rows record no base, so the
//           base the gate ran on is S_old's own parent), P_new = N's first
//           parent.
//   (a) `git diff B_old S_old -- <whole tree> ':(exclude)web'` is
//       BYTE-IDENTICAL to `git diff P_new N -- <same pathspec>`, and
//       neither is empty (an empty non-web diff is a web-only item: the web
//       lane's own attestation is its path, not this one).
//   (b) the tip moved web-only: B_old is a STRICT ancestor of P_new and the
//       tree change B_old -> P_new (`git diff-tree -r -z --no-renames`,
//       MergeAdmission's parser) touches only paths under web/, none of
//       them a symlink or a gitlink.
// Together: the non-web trees of B_old and P_new are equal (b) and the
// non-web changes on top of them are equal (a), so N's non-web tree is
// S_old's -- exactly what the full gate ran.
//
// THIS IS A SECURITY BOUNDARY (a wrong "ok" lands ungated C++ on the
// primary): every doubt -- a git error, a git timeout, the budget spent, a
// root commit, a parse error -- is a refusal with a reason. The diffs are
// run with --no-color --no-ext-diff --no-textconv --no-renames --binary
// --full-index so no textconv/external driver can hide a byte, a binary
// change shows its content, and both sides run under the same config.
//
// Runs git and nothing else: no DB, no dispatch_mutex_, no registry. A
// caller holding dispatch_mutex_ must release it (UnlockForSlowIo) around it.

#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    // The literal web/ subtree the rule names ("everything
    // under web/") -- deliberately NOT the profile's webTest.paths, so a
    // profile edit can never widen what (b) accepts.
    inline constexpr std::string_view kRebasedWebOnlyWebDir = "web";

    struct RebasedWebOnlyCheck
    {
        bool ok = false;
        // Which rule refused: "a" | "b" | "input" (a bad sha, a root
        // commit, the same commit twice) | "git" (git failed, timed out or
        // the budget ran out). "" when ok.
        std::string failed;
        std::string reason; // one sentence, "" when ok
        std::string old_sha;        // S_old, lowercased
        std::string old_base_sha;   // B_old (S_old^1), "" when not resolved
        std::string new_sha;        // N, lowercased
        std::string new_parent_sha; // P_new (N^1), "" when not resolved
        std::size_t non_web_diff_bytes = 0; // size of the (identical) ':(exclude)web' diff when ok
    };

    // `repo_dir`: any directory of the repository whose object store holds
    // both commits (the caller's own worktree). `old_sha` / `new_sha` must be
    // full 40-hex shas. Every git call shares ONE deadline.
    [[nodiscard]] RebasedWebOnlyCheck verify_rebased_web_only(
        const std::filesystem::path& repo_dir, std::string_view old_sha, std::string_view new_sha, int total_timeout_ms = 20000);
} // namespace kaarne::Mcp
