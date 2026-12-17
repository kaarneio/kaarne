// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The request side of the images on a question, on its ruling and
// on a proposal: ONE parser for every door (the `work` tool's ask / plan
// questions[] / answer / propose, and later the HTTP routes), built on
// channel_attachments::parse_channel_attachments so the caps and the visible
// marker are the channels' own:
//   * at most 6 items per slot, 7 MB of base64 each;
//   * a malformed list or item is a hard refusal (the error string);
//   * an over-cap or non-base64 item is DROPPED with a visible
//     "[attachment not delivered: <name> (<reason>)]" line
//     (channel_attachments::fold_dropped_markers) and listed in
//     droppedAttachments (channel_attachments::dropped_json).
// On top of that a question takes IMAGES ONLY: the claimed mediaType must be
// image/png, image/jpeg, image/gif or image/webp AND the first bytes must be
// one of those four formats; anything else is dropped the same visible way.
// The stored type is the one the bytes say (a JPEG sent as image/png is
// stored as image/jpeg), so a reader is never handed a type its bytes
// contradict.
//
// An item given by `path` ({path, name?}) is the daemon-reads-the-file form.
// The parser routes it by the caller's PathAccess:
//   Refuse       a hard refusal -- every HTTP door, a remote principal, the
//                operator: only an agent session of this machine may name a file;
//   Read         the file is read by PathAccess::read and then treated like a
//                base64 image (the first bytes decide, the same visible drop);
//   Unavailable  dropped with a visible line -- what a caller that never
//                wired a reader gets, so a missing wiring is never a read.
// path_access (below) is the ONE reader: it reads a file only when
// locate_content_path (Mcp/ContentRoutes.hpp -- the screen, the
// weakly_canonical containment, the reparse-point and dot-component refusals)
// places it under a root the calling session may read. No second allow-list.
//
// The parser and the JSON helpers take no lock. load_images reads the caller's
// connection. path_access's reader does its Storage reads on deps.db (the
// caller holds dispatch_mutex_) and every filesystem call with it released.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Tools/ChannelAttachments.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp"
#include "kaarne/Storage/ChannelStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/QuestionAttachmentStore.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    struct ToolDeps;
}

namespace kaarne::Mcp::Tools::question_attachments
{
    // How the parser treats an item given by `path`.
    enum class PathForm
    {
        // A hard refusal (PathAccess::refusal): a caller that may not name a
        // file on this machine -- a browser, a phone, any HTTP route, a remote
        // principal, the operator.
        Refuse,
        // Dropped with the visible line (kPathUnavailableReason) and listed in
        // droppedAttachments: a caller with no reader wired.
        Unavailable,
        // Read through PathAccess::read (an agent session of this machine).
        // With no reader set it behaves as Unavailable.
        Read,
    };

    inline constexpr std::string_view kPathRefusedMessage =
        "An attachment by `path` is not accepted over HTTP; send mediaType and base64 data.";
    inline constexpr std::string_view kPathSessionOnlyMessage =
        "An attachment by `path` is read only for an agent session of this machine; send mediaType and base64 data.";
    inline constexpr std::string_view kPathUnavailableReason = "path form not available yet";
    // ONE reason for everything the fence refuses -- outside every root, a
    // root the session may not read, `..`, a UNC or relative spelling, a link,
    // a hidden folder, a directory, a file that is not there -- so the line
    // never says which of them it was.
    inline constexpr std::string_view kPathNotAllowedReason =
        "not a readable file under your worktree, your attachment folder or a content root";
    inline constexpr std::string_view kPathTooLargeReason = "too large";
    inline constexpr std::string_view kNotAnImageTypeReason = "not an image type: png, jpeg, gif or webp only";
    inline constexpr std::string_view kNotAnImageContentReason = "content is not a png, jpeg, gif or webp image";

    // The largest file a `path` item may name: what 7 MB of base64 decodes to,
    // so the two forms have the same cap.
    inline constexpr std::size_t kPathFileMaxBytes = channel_attachments::kChannelAttachmentBase64Max / 4 * 3;

    // Reads one `path` item: the file's bytes, or the reason the item is
    // dropped (a path that cannot be read is a dropped attachment with its
    // visible line, never a failed call).
    using PathReader = std::function<std::expected<std::string, std::string>(const std::string& path)>;

    // What a caller may do with `path` items. Converts from a bare PathForm
    // (the HTTP routes pass PathForm::Refuse), so a caller that names only the
    // form keeps the default refusal text and has no reader.
    struct PathAccess
    {
        PathForm form = PathForm::Refuse;
        std::string refusal{kPathRefusedMessage}; // Refuse: the caller's 400 / invalid-params text
        PathReader read;                          // Read

        PathAccess() = default;
        PathAccess(PathForm form_value) : form(form_value) {} // NOLINT(google-explicit-constructor): the form alone is a PathAccess
    };

    using DroppedAttachment = channel_attachments::DroppedChannelAttachment;

    struct QuestionAttachmentBatch
    {
        std::vector<Storage::ChannelAttachmentInput> accepted; // decoded images, request order, media_type = what the bytes are
        std::vector<DroppedAttachment> dropped;                // request order
    };

    // "image/png" | "image/jpeg" | "image/gif" | "image/webp" by the first
    // bytes; nullopt for anything else (too short included).
    [[nodiscard]] std::optional<std::string_view> sniff_image_type(std::string_view bytes);

    // `items` = the request's `attachments` value (null / absent => an empty
    // batch). The error string is the caller's 400 / invalid-params message.
    [[nodiscard]] std::expected<QuestionAttachmentBatch, std::string> parse_question_attachments(
        const nlohmann::json& items, const PathAccess& paths);

    // The `path` rule for the caller of a `work` tool action:
    //   * `local_caller` false (an HTTP transport, or any authenticated
    //     principal): Refuse with kPathRefusedMessage;
    //   * a local caller that is not an agent session (the operator on stdio):
    //     Refuse with kPathSessionOnlyMessage;
    //   * an agent session of this machine (deps.own_agent_session_id: the
    //     nested per-session server the daemon spawned): Read. The reader
    //     admits a path only when Mcp::locate_content_path places it under
    //       - the evidence root, and its first folder is a task id of
    //         the session's own workspace;
    //       - the build-log root (logs and screenshot folders);
    //       - the local root of a repo visible from the session's workspace
    //         (its own repos, repos of no workspace, one hop of
    //         workspace_link -- visible_repo_ids' three branches for a member
    //         of exactly that workspace), the deepest registered repo that
    //         contains the path being visible too;
    //       - the session's own worktree (its working_dir, when that lies
    //         under the central worktrees root);
    //       - the session's own attachment folder (WaitAttachments.hpp).
    //     It then must be a regular file of at most kPathFileMaxBytes. A
    //     session with no agent_session row reads nothing.
    // The reader keeps `deps` by reference: use the PathAccess inside the tool
    // call that made it. Its scope (session row, repo roots) is read once, on
    // the first `path` item.
    [[nodiscard]] PathAccess path_access(ToolDeps& deps, bool local_caller);
    // local_caller = the stdio transport with no principal.
    [[nodiscard]] PathAccess path_access(ToolDeps& deps, const CallContext& context);

    // `removeAttachments`: null / absent => none; else an array of image
    // numbers (the `n` of the ruling's images), each an integer >= 0.
    [[nodiscard]] std::expected<std::vector<int>, std::string> parse_remove_attachments(const nlohmann::json& value);

    // The cap of a slot that already holds images. The
    // parser caps one REQUEST at 6 items; a re-answer keeps the ruling's
    // images and appends, so the slot is capped where it is written: the
    // images that stay plus the ones taken now are at most
    // kChannelAttachmentsMax. An image over that is dropped like every other
    // refused entry -- the visible line and a droppedAttachments item.
    inline constexpr std::string_view kSlotFullReason = "over the limit of 6 images here; remove one first";

    // How many more images the slot (`slot`, `proposal_id`) may take:
    // kChannelAttachmentsMax minus its rows in `records` (any slots of one
    // question, as list_question_attachments returns them) whose n is not in
    // `remove`. An n in `remove` that is not there, or listed twice, frees
    // nothing extra. 0 for a full slot and for one already over the cap.
    [[nodiscard]] std::size_t slot_room(const std::vector<Storage::QuestionAttachmentRecord>& records, Storage::QuestionAttachmentSlot slot,
        std::string_view proposal_id, const std::vector<int>& remove);

    // The dropped entries for files[room..] (request order, kSlotFullReason);
    // the caller keeps files[0..room). Empty when they all fit.
    [[nodiscard]] std::vector<DroppedAttachment> over_cap(const std::vector<Storage::ChannelAttachmentInput>& files, std::size_t room);

    // The stored images of one slot as the tool lists them:
    // [{n, name, mediaType, bytes}] -- metadata only, never bytes.
    [[nodiscard]] nlohmann::json attachments_json(const std::vector<Storage::QuestionAttachmentRecord>& records);

    // Standard-alphabet base64 with padding: what decode_attachment_base64 reads.
    [[nodiscard]] std::string encode_base64(std::string_view bytes);

    // The bytes of `records` as message images (base64), in order. A record
    // whose bytes are gone is left out; `record_of[i]` is the index in
    // `records` that images[i] came from.
    struct LoadedImages
    {
        std::vector<Orchestrator::UserImageAttachment> images;
        std::vector<std::size_t> record_of;
    };
    [[nodiscard]] std::expected<LoadedImages, Error> load_images(
        Storage::Database& db, const std::vector<Storage::QuestionAttachmentRecord>& records);
} // namespace kaarne::Mcp::Tools::question_attachments
