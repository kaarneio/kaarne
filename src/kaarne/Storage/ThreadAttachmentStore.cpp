// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ThreadAttachmentStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    std::expected<void, Error> insert_thread_attachments(
        Database& db, std::string_view mailbox_id, const std::vector<ChannelAttachmentInput>& attachments)
    {
        int n = 0;
        for (const auto& attachment : attachments)
        {
            const std::string blob_id = sha256_hex(attachment.content);
            if (auto stored = store_blob(db, blob_id, attachment.content); !stored)
            {
                return std::unexpected(stored.error());
            }
            auto insert = Statement::create(db,
                "INSERT INTO thread_attachment (mailbox_id, n, blob_id, name, media_type, bytes) VALUES (?1, ?2, ?3, ?4, ?5, ?6)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            const std::string name = attachment_display_name(attachment.name, n + 1);
            for (auto bound : {insert->bind(1, mailbox_id), insert->bind(2, static_cast<std::int64_t>(n)), insert->bind(3, blob_id),
                     insert->bind(4, name), insert->bind(5, attachment.media_type),
                     insert->bind(6, static_cast<std::int64_t>(attachment.content.size()))})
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
        return {};
    }

    std::expected<std::unordered_map<std::string, std::vector<ThreadAttachmentRecord>>, Error> list_thread_attachments(
        Database& db, std::string_view thread_id)
    {
        auto select = Statement::create(db,
            "SELECT a.mailbox_id, a.n, a.blob_id, a.name, a.media_type, a.bytes FROM thread_attachment a "
            "JOIN mailbox m ON m.id = a.mailbox_id WHERE m.thread_id = ?1 ORDER BY a.mailbox_id, a.n");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto bound = select->bind(1, thread_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::unordered_map<std::string, std::vector<ThreadAttachmentRecord>> out;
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
            ThreadAttachmentRecord record{
                .mailbox_id = select->column_text(0),
                .index = static_cast<int>(select->column_int64(1)),
                .blob_id = select->column_text(2),
                .name = select->column_text(3),
                .media_type = select->column_text(4),
                .bytes = select->column_int64(5),
            };
            out[record.mailbox_id].push_back(std::move(record));
        }
        return out;
    }

    std::expected<std::optional<ThreadAttachmentContent>, Error> read_thread_attachment(
        Database& db, std::string_view thread_id, std::string_view mailbox_id, int index)
    {
        if (index < 0)
        {
            return std::optional<ThreadAttachmentContent>{};
        }
        auto select = Statement::create(db,
            "SELECT a.mailbox_id, a.n, a.blob_id, a.name, a.media_type, a.bytes FROM thread_attachment a "
            "JOIN mailbox m ON m.id = a.mailbox_id WHERE a.mailbox_id = ?1 AND m.thread_id = ?2 AND a.n = ?3");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        for (auto bound : {select->bind(1, mailbox_id), select->bind(2, thread_id), select->bind(3, static_cast<std::int64_t>(index))})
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
            return std::optional<ThreadAttachmentContent>{};
        }
        ThreadAttachmentRecord record{
            .mailbox_id = select->column_text(0),
            .index = static_cast<int>(select->column_int64(1)),
            .blob_id = select->column_text(2),
            .name = select->column_text(3),
            .media_type = select->column_text(4),
            .bytes = select->column_int64(5),
        };
        auto content = read_blob(db, record.blob_id);
        if (!content)
        {
            return std::unexpected(content.error());
        }
        if (!*content)
        {
            return std::optional<ThreadAttachmentContent>{};
        }
        return std::optional<ThreadAttachmentContent>{ThreadAttachmentContent{.attachment = std::move(record), .content = std::move(**content)}};
    }
} // namespace kaarne::Storage
