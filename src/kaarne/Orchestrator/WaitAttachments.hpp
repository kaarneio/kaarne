// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// An image-bearing message that reaches an agent inside a wait
// (orchestrator wait / build wait, AgentSessionRegistry's wait window) is
// delivered IN that wait result: each image's decoded bytes are written to
// a file under a per-session directory, and the wait result names the
// files (messages[].attachments[].path + one line per file in the message
// text) so the agent opens them with its own Read tool in the same turn.
// Replaces the earlier pointer ("[attachment message queued for your
// next turn: ...]") and the second, next-turn delivery that came with it.
//
// Directory: <root>/<session-id>/, root = KAARNE_ATTACHMENTS_ROOT verbatim
// when set, else kaarne_home_dir()/"attachments" (~/.kaarne/attachments, or
// KAARNE_HOME/attachments -- every HermeticRoot test is isolated through
// KAARNE_HOME). Outside every worktree (never dirties a checkout, never the
// primary checkout's live .kaarne state dir), keyed by session id, removed
// with the session (remove_wait_attachments_dir, called by both delete
// paths).
//
// Plain file I/O: no lock of any kind is taken here and no caller may hold
// AgentSessionRegistry::mutex_ (or dispatch_mutex_) across these calls.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace kaarne::Orchestrator
{
    // One saved file. `name` falls back to the media type when the sender
    // supplied none (never empty); `bytes` is the real decoded size.
    struct SavedWaitAttachment
    {
        std::string name;
        std::size_t bytes = 0;
        std::string kind;
        std::string path; // absolute, UTF-8
    };

    // KAARNE_ATTACHMENTS_ROOT, else kaarne_home_dir() / "attachments".
    [[nodiscard]] std::filesystem::path wait_attachments_root();

    // <root>/<session_id>, or an Error for an id that is empty or is not a
    // plain single path component (never escapes `root`).
    [[nodiscard]] std::expected<std::filesystem::path, Error> wait_attachments_dir(
        const std::filesystem::path& root, const std::string& session_id);

    // Decodes and writes every image (in order) under wait_attachments_dir.
    // All or nothing: on any failure (malformed base64, a write error) the
    // files this call already wrote are removed and an Error comes back --
    // the caller then delivers the message through the ordinary path with
    // its real images, so nothing is lost. Each file is written to a
    // temporary name and renamed, so a reader never sees a partial file.
    [[nodiscard]] std::expected<std::vector<SavedWaitAttachment>, Error> save_wait_attachments(
        const std::filesystem::path& root, const std::string& session_id, const std::vector<UserImageAttachment>& images);

    // The text appended to the delivered message, one line per file:
    // "\n[attachment saved for you: <name> (<kind>, N bytes): <path> -- open
    // it with your Read tool]". Empty for no attachments. Lives in the
    // message TEXT so every text-only consumer (a leftover re-queue, a dead
    // window's stash, an inbound re-delivery, an older proxy client) keeps
    // the path without a wire-format change.
    [[nodiscard]] std::string wait_attachment_lines(const std::vector<SavedWaitAttachment>& saved);

    // Best-effort removal of <root>/<session_id> (a session delete). Returns
    // true when the directory is gone afterwards (or never existed).
    bool remove_wait_attachments_dir(const std::filesystem::path& root, const std::string& session_id);
} // namespace kaarne::Orchestrator
