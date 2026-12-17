// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <optional>

namespace kaarne::Orchestrator
{
    // The single on-disk mapping from a linked worktree to its main checkout
    // (it
    // replaces the copies ToolsBuild.cpp and MergeAdmission.cpp each carried).
    //
    // `worktree` is a linked worktree: its `.git` is a FILE
    // `gitdir: <main>/.git/worktrees/<name>`, whose `commondir` points back to
    // `<main>/.git` and whose `gitdir` back-reference names that very `.git`
    // file. Returns the main checkout. nullopt for a main checkout, a
    // bare/odd layout, or any metadata that does not check out -- every doubt
    // fails closed.
    //
    // Read from disk, no git process and no ToolDeps: a nested server may run
    // under another OS user, where git's safe.directory check would reject the
    // checkout. Paths are compared canonical and case-insensitively, and every
    // metadata line is right-trimmed (a CR-terminated `.git` file).
    [[nodiscard]] std::optional<std::filesystem::path> linked_worktree_main_checkout(const std::filesystem::path& worktree);
} // namespace kaarne::Orchestrator
