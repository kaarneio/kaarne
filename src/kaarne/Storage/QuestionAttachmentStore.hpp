// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The images of a question, of its ruling
// and of each proposal. The third sibling of channel_attachment (ChannelStore)
// and thread_attachment (ThreadAttachmentStore): bytes in the content-addressed
// blob table, one question_attachment row per file
//   (question_id FK question ON DELETE CASCADE, slot question|ruling|proposal,
//    proposal_id '' unless slot = proposal, n, blob_id, name, media_type, bytes,
//    added_by, added_at; PK(question_id, slot, proposal_id, n)).
//
// `n` is the file's number within its slot. It is STABLE for the row's life:
// removing a file deletes its row and leaves a gap, the others keep their n.
// A new file takes the slot's highest n + 1, so the n of a removed LAST file
// can be given out again -- a reader that addresses a file by n must not cache
// the bytes without a validator (blob_id is one).
//
// Retention: rows live as long as their question; removing an
// image deletes its row and leaves the blob bytes, as the two siblings do.
// No caps here: how many files, how large and which types is the caller's rule
// (Mcp/Tools/ChannelAttachments.hpp), exactly as for the two siblings.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/ChannelStore.hpp" // ChannelAttachmentInput (decoded bytes)
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    enum class QuestionAttachmentSlot
    {
        Question, // attached when the question was asked
        Ruling,   // attached to the ruling (the answer)
        Proposal, // attached to one proposal; the record names it
    };

    // 'question' | 'ruling' | 'proposal' -- the stored text.
    [[nodiscard]] std::string_view question_attachment_slot_text(QuestionAttachmentSlot slot);

    struct QuestionAttachmentRecord
    {
        std::string question_id;
        QuestionAttachmentSlot slot = QuestionAttachmentSlot::Question;
        std::string proposal_id; // "" unless slot == Proposal
        int index{};             // n: stable within the slot, gaps allowed
        std::string blob_id;
        std::string name;
        std::string media_type;
        std::int64_t bytes{};
        std::optional<std::int64_t> added_by; // nullopt = the operator, or a principal since removed
        std::string added_at;
    };

    // Stores each file's bytes (store_blob, idempotent: the same bytes attached
    // twice are one blob) and one row per file, in order, n continuing after the
    // slot's highest n (0.. on an empty slot). `proposal_id` must be non-empty
    // exactly when `slot` is Proposal. Joins the caller's transaction when one
    // is open (create_questions / answer_question / propose_answer call it
    // inside theirs), else opens its own: all the files land or none. An unknown
    // question is refused by the foreign key.
    [[nodiscard]] std::expected<void, Error> insert_question_attachments(Database& db, std::string_view question_id,
        QuestionAttachmentSlot slot, std::string_view proposal_id, const std::vector<ChannelAttachmentInput>& attachments,
        std::optional<std::int64_t> added_by);

    // Deletes the rows of the slot whose n is in `indices` and returns how many
    // rows went. An n that is not there removes nothing and is not an error (the
    // caller compares the count when it must be exact); a repeated n counts once.
    // The blob bytes stay. Same transaction rule as the insert.
    [[nodiscard]] std::expected<int, Error> remove_question_attachments(Database& db, std::string_view question_id,
        QuestionAttachmentSlot slot, std::string_view proposal_id, const std::vector<int>& indices);

    // Every attachment of one question, all three slots, metadata only -- ONE
    // query. Each (slot, proposal_id) group is in n order.
    [[nodiscard]] std::expected<std::vector<QuestionAttachmentRecord>, Error> list_question_attachments(
        Database& db, std::string_view question_id);

    // The same for MANY questions, keyed by question id (a question without
    // attachments has no key): one query per kQuestionAttachmentIdsPerQuery ids,
    // so a listing of a few hundred questions pays ONE query, never one per row.
    // Repeated ids are asked for once; an empty list runs no query.
    inline constexpr std::size_t kQuestionAttachmentIdsPerQuery = 2000;
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<QuestionAttachmentRecord>>, Error> list_question_attachments_for(
        Database& db, std::span<const std::string> question_ids);

    struct QuestionAttachmentContent
    {
        QuestionAttachmentRecord attachment;
        std::string content;
    };

    // File n of the slot, with its bytes. nullopt (not an error) for an unknown
    // question, a file of another question or slot, an n that is not there
    // (negative included), or a blob whose bytes are gone.
    [[nodiscard]] std::expected<std::optional<QuestionAttachmentContent>, Error> read_question_attachment(Database& db,
        std::string_view question_id, QuestionAttachmentSlot slot, std::string_view proposal_id, int index);
} // namespace kaarne::Storage
