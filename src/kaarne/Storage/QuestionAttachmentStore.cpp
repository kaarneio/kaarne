// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/QuestionAttachmentStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <ctime>
#include <unordered_set>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kColumns =
            "question_id, slot, proposal_id, n, blob_id, name, media_type, bytes, added_by, added_at";

        [[nodiscard]] std::optional<QuestionAttachmentSlot> slot_from_text(std::string_view text)
        {
            if (text == "question")
            {
                return QuestionAttachmentSlot::Question;
            }
            if (text == "ruling")
            {
                return QuestionAttachmentSlot::Ruling;
            }
            if (text == "proposal")
            {
                return QuestionAttachmentSlot::Proposal;
            }
            return std::nullopt;
        }

        // "YYYY-MM-DD HH:MM:SS" UTC, computed here and bound (the BriefStore
        // rule: the portable SQL subset, no dialect token in this file) -- the
        // text shape question.created_at has.
        [[nodiscard]] std::string now_text()
        {
            std::tm tm{};
            if (!Platform::utc_tm(std::time(nullptr), tm))
            {
                return "1970-01-01 00:00:00";
            }
            char buffer[32] = {};
            const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
            return std::string(buffer, n);
        }

        // proposal_id is set exactly when the slot is 'proposal'. The table has
        // no CHECK for the pair (Schema.cpp kQuestionAttachmentDdl): this store
        // is its only writer and refuses it here, with a sentence.
        [[nodiscard]] std::expected<void, Error> check_slot(QuestionAttachmentSlot slot, std::string_view proposal_id)
        {
            if ((slot == QuestionAttachmentSlot::Proposal) == proposal_id.empty())
            {
                return std::unexpected(Error{.code = 0,
                    .message = slot == QuestionAttachmentSlot::Proposal
                                   ? "question attachment: the proposal slot needs a proposal id"
                                   : "question attachment: only the proposal slot takes a proposal id"});
            }
            return {};
        }

        [[nodiscard]] std::expected<QuestionAttachmentRecord, Error> read_record(const Statement& row)
        {
            const std::string slot_text = row.column_text(1);
            const auto slot = slot_from_text(slot_text);
            if (!slot)
            {
                return std::unexpected(Error{.code = 0, .message = "question attachment: unknown slot `" + slot_text + "`"});
            }
            QuestionAttachmentRecord record{
                .question_id = row.column_text(0),
                .slot = *slot,
                .proposal_id = row.column_text(2),
                .index = static_cast<int>(row.column_int64(3)),
                .blob_id = row.column_text(4),
                .name = row.column_text(5),
                .media_type = row.column_text(6),
                .bytes = row.column_int64(7),
                .added_by = std::nullopt,
                .added_at = row.column_text(9),
            };
            if (!row.column_is_null(8))
            {
                record.added_by = row.column_int64(8);
            }
            return record;
        }

        // Join the caller's transaction when one is open (Transaction does not
        // nest), else open one: the idiom of ChannelStore's append_channel_post.
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> join_or_begin(Database& db)
        {
            std::optional<Transaction> own;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own.emplace(std::move(*begun));
            }
            return own;
        }

        [[nodiscard]] std::expected<void, Error> commit_own(std::optional<Transaction>& own)
        {
            return own ? own->commit() : std::expected<void, Error>{};
        }

        // "?1, ?2, ..." for `count` placeholders starting at `first`.
        [[nodiscard]] std::string placeholders(std::size_t first, std::size_t count)
        {
            std::string out;
            for (std::size_t i = 0; i < count; ++i)
            {
                out += (i == 0 ? "?" : ", ?") + std::to_string(first + i);
            }
            return out;
        }
    } // namespace

    std::string_view question_attachment_slot_text(QuestionAttachmentSlot slot)
    {
        switch (slot)
        {
        case QuestionAttachmentSlot::Question:
            return "question";
        case QuestionAttachmentSlot::Ruling:
            return "ruling";
        case QuestionAttachmentSlot::Proposal:
            return "proposal";
        }
        return "question";
    }

    std::expected<void, Error> insert_question_attachments(Database& db, std::string_view question_id, QuestionAttachmentSlot slot,
        std::string_view proposal_id, const std::vector<ChannelAttachmentInput>& attachments, std::optional<std::int64_t> added_by)
    {
        if (auto checked = check_slot(slot, proposal_id); !checked)
        {
            return checked;
        }
        if (attachments.empty())
        {
            return {};
        }
        auto own = join_or_begin(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        const std::string_view slot_text = question_attachment_slot_text(slot);
        const std::string added_at = now_text(); // one stamp for the files of one call

        std::int64_t n = 0;
        {
            auto next = Statement::create(db,
                "SELECT COALESCE(MAX(n) + 1, 0) FROM question_attachment WHERE question_id = ?1 AND slot = ?2 AND proposal_id = ?3");
            if (!next)
            {
                return std::unexpected(next.error());
            }
            for (auto bound : {next->bind(1, question_id), next->bind(2, slot_text), next->bind(3, proposal_id)})
            {
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            auto row = next->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                n = next->column_int64(0);
            }
        }

        for (const auto& attachment : attachments)
        {
            const std::string blob_id = sha256_hex(attachment.content);
            if (auto stored = store_blob(db, blob_id, attachment.content); !stored)
            {
                return std::unexpected(stored.error());
            }
            auto insert = Statement::create(db,
                "INSERT INTO question_attachment (question_id, slot, proposal_id, n, blob_id, name, media_type, bytes, added_by, added_at) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            const std::string name = attachment_display_name(attachment.name, static_cast<int>(n) + 1);
            for (auto bound : {insert->bind(1, question_id), insert->bind(2, slot_text), insert->bind(3, proposal_id), insert->bind(4, n),
                     insert->bind(5, blob_id), insert->bind(6, name), insert->bind(7, attachment.media_type),
                     insert->bind(8, static_cast<std::int64_t>(attachment.content.size())),
                     added_by ? insert->bind(9, *added_by) : insert->bind_null(9), insert->bind(10, std::string_view(added_at))})
            {
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            if (auto stepped = insert->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
            ++n;
        }
        return commit_own(*own);
    }

    std::expected<int, Error> remove_question_attachments(Database& db, std::string_view question_id, QuestionAttachmentSlot slot,
        std::string_view proposal_id, const std::vector<int>& indices)
    {
        if (auto checked = check_slot(slot, proposal_id); !checked)
        {
            return std::unexpected(checked.error());
        }
        std::vector<int> wanted;
        wanted.reserve(indices.size());
        for (const int index : indices)
        {
            if (index >= 0)
            {
                wanted.push_back(index);
            }
        }
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        if (wanted.empty())
        {
            return 0;
        }
        auto own = join_or_begin(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        const std::string_view slot_text = question_attachment_slot_text(slot);
        int removed = 0;
        for (const int index : wanted)
        {
            auto erase = Statement::create(db,
                "DELETE FROM question_attachment WHERE question_id = ?1 AND slot = ?2 AND proposal_id = ?3 AND n = ?4");
            if (!erase)
            {
                return std::unexpected(erase.error());
            }
            for (auto bound : {erase->bind(1, question_id), erase->bind(2, slot_text), erase->bind(3, proposal_id),
                     erase->bind(4, static_cast<std::int64_t>(index))})
            {
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            if (auto stepped = erase->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
            removed += db.changes();
        }
        if (auto committed = commit_own(*own); !committed)
        {
            return std::unexpected(committed.error());
        }
        return removed;
    }

    std::expected<std::vector<QuestionAttachmentRecord>, Error> list_question_attachments(Database& db, std::string_view question_id)
    {
        auto select = Statement::create(db,
            "SELECT " + std::string(kColumns) + " FROM question_attachment WHERE question_id = ?1 ORDER BY slot, proposal_id, n");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto bound = select->bind(1, question_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<QuestionAttachmentRecord> out;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            auto record = read_record(*select);
            if (!record)
            {
                return std::unexpected(record.error());
            }
            out.push_back(std::move(*record));
        }
        return out;
    }

    std::expected<std::unordered_map<std::string, std::vector<QuestionAttachmentRecord>>, Error> list_question_attachments_for(
        Database& db, std::span<const std::string> question_ids)
    {
        std::unordered_map<std::string, std::vector<QuestionAttachmentRecord>> out;
        std::vector<std::string_view> ids;
        {
            std::unordered_set<std::string_view> seen;
            ids.reserve(question_ids.size());
            for (const auto& id : question_ids)
            {
                if (seen.insert(id).second)
                {
                    ids.emplace_back(id);
                }
            }
        }
        // One statement per kQuestionAttachmentIdsPerQuery ids: far below the
        // bound-parameter limit of either backend (AgentPermissionDenialStore's
        // chunk discipline), and one statement for any ordinary listing.
        for (std::size_t offset = 0; offset < ids.size(); offset += kQuestionAttachmentIdsPerQuery)
        {
            const std::size_t count = std::min(kQuestionAttachmentIdsPerQuery, ids.size() - offset);
            auto select = Statement::create(db,
                "SELECT " + std::string(kColumns) + " FROM question_attachment WHERE question_id IN (" + placeholders(1, count) +
                    ") ORDER BY question_id, slot, proposal_id, n");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                if (auto bound = select->bind(static_cast<int>(i) + 1, ids[offset + i]); !bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            for (;;)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                auto record = read_record(*select);
                if (!record)
                {
                    return std::unexpected(record.error());
                }
                auto& list = out[record->question_id];
                list.push_back(std::move(*record));
            }
        }
        return out;
    }

    std::expected<std::optional<QuestionAttachmentContent>, Error> read_question_attachment(Database& db, std::string_view question_id,
        QuestionAttachmentSlot slot, std::string_view proposal_id, int index)
    {
        // A slot/proposal pair that cannot exist names no file: the same quiet
        // nullopt as any other miss (a route answers one 404 for all of them).
        if (index < 0 || !check_slot(slot, proposal_id))
        {
            return std::optional<QuestionAttachmentContent>{};
        }
        auto select = Statement::create(db,
            "SELECT " + std::string(kColumns) +
                " FROM question_attachment WHERE question_id = ?1 AND slot = ?2 AND proposal_id = ?3 AND n = ?4");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        for (auto bound : {select->bind(1, question_id), select->bind(2, question_attachment_slot_text(slot)), select->bind(3, proposal_id),
                 select->bind(4, static_cast<std::int64_t>(index))})
        {
            if (!bound)
            {
                return std::unexpected(bound.error());
            }
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<QuestionAttachmentContent>{};
        }
        auto record = read_record(*select);
        if (!record)
        {
            return std::unexpected(record.error());
        }
        auto content = read_blob(db, record->blob_id);
        if (!content)
        {
            return std::unexpected(content.error());
        }
        if (!*content)
        {
            return std::optional<QuestionAttachmentContent>{};
        }
        return std::optional<QuestionAttachmentContent>{
            QuestionAttachmentContent{.attachment = std::move(*record), .content = std::move(**content)}};
    }
} // namespace kaarne::Storage
