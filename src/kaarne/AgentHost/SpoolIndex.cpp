// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AgentHost/SpoolIndex.hpp"

#include "kaarne/AgentHost/Frames.hpp" // put_u64 / get_u64

#include <algorithm>
#include <iterator>
#include <system_error>
#include <utility>

namespace kaarne::AgentHost
{
    DelimiterScanner::DelimiterScanner(std::string delimiter) : delimiter_(std::move(delimiter))
    {
        if (delimiter_.empty())
        {
            delimiter_ = "\n"; // a spec with an empty delimiter is refused earlier; never scan for nothing
        }
    }

    void DelimiterScanner::scan(std::string_view chunk, std::uint64_t chunk_offset, std::vector<std::uint64_t>& hits)
    {
        if (chunk.empty())
        {
            return;
        }
        std::string buffer;
        buffer.reserve(carry_.size() + chunk.size());
        buffer.append(carry_);
        buffer.append(chunk);
        const std::uint64_t buffer_start = chunk_offset - carry_.size();
        const std::string_view view(buffer);
        std::size_t from = 0;
        for (;;)
        {
            const std::size_t at = view.find(delimiter_, from);
            if (at == std::string_view::npos)
            {
                break;
            }
            const std::uint64_t start = buffer_start + at;
            if (start >= next_allowed_)
            {
                const std::uint64_t end = start + delimiter_.size();
                hits.push_back(end);
                next_allowed_ = end;
                from = at + delimiter_.size();
            }
            else
            {
                from = at + 1;
            }
        }
        const std::size_t keep = std::min(delimiter_.size() - 1, buffer.size());
        carry_.assign(buffer, buffer.size() - keep, keep);
    }

    std::expected<SpoolIndex, std::string> SpoolIndex::create(const std::filesystem::path& path)
    {
        std::error_code ec;
        if (std::filesystem::exists(path, ec))
        {
            return std::unexpected("index file already exists: " + path.string());
        }
        SpoolIndex index;
        index.path_ = path;
        index.file_.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!index.file_)
        {
            return std::unexpected("cannot create index file " + path.string());
        }
        return index;
    }

    std::expected<void, std::string> SpoolIndex::append(const std::vector<std::uint64_t>& offsets)
    {
        if (offsets.empty())
        {
            return {};
        }
        std::string bytes;
        bytes.reserve(offsets.size() * 8);
        for (const std::uint64_t offset : offsets)
        {
            put_u64(bytes, offset);
        }
        entries_.insert(entries_.end(), offsets.begin(), offsets.end());
        if (!file_.is_open())
        {
            file_.open(path_, std::ios::binary | std::ios::out | std::ios::app);
        }
        file_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file_.flush();
        if (!file_)
        {
            return std::unexpected("index append failed: " + path_.string());
        }
        return {};
    }

    bool SpoolIndex::contains(std::uint64_t offset) const
    {
        return std::binary_search(entries_.begin(), entries_.end(), offset);
    }

    std::expected<std::size_t, std::string> SpoolIndex::drop_below(std::uint64_t base)
    {
        const auto first_kept = std::lower_bound(entries_.begin(), entries_.end(), base);
        const std::size_t dropped = static_cast<std::size_t>(first_kept - entries_.begin());
        if (dropped == 0)
        {
            return std::size_t{0};
        }
        entries_.erase(entries_.begin(), first_kept);
        std::string bytes;
        bytes.reserve(entries_.size() * 8);
        for (const std::uint64_t offset : entries_)
        {
            put_u64(bytes, offset);
        }
        std::filesystem::path tmp = path_;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::out | std::ios::trunc);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            if (!out)
            {
                return std::unexpected("index rewrite failed: " + tmp.string());
            }
        }
        file_.close();
        std::error_code ec;
        std::filesystem::rename(tmp, path_, ec);
        if (ec)
        {
            std::filesystem::remove(tmp, ec);
            // The in-memory list is already right; the file keeps extra (older) entries, which only ever widen
            // what a dead-host ingest would accept -- reported, not fatal.
            file_.open(path_, std::ios::binary | std::ios::out | std::ios::app);
            return std::unexpected("index rename failed: " + path_.string());
        }
        file_.open(path_, std::ios::binary | std::ios::out | std::ios::app);
        return dropped;
    }

    void SpoolIndex::close()
    {
        if (file_.is_open())
        {
            file_.close();
        }
    }

    bool SpoolIndex::remove()
    {
        close();
        if (path_.empty())
        {
            return true;
        }
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        return !ec;
    }

    std::expected<std::vector<std::uint64_t>, std::string> SpoolIndex::read_file(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return std::unexpected("cannot open index file " + path.string());
        }
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (bytes.size() % 8 != 0)
        {
            return std::unexpected("index file size is not a multiple of 8: " + path.string());
        }
        std::vector<std::uint64_t> entries;
        entries.reserve(bytes.size() / 8);
        for (std::size_t at = 0; at < bytes.size(); at += 8)
        {
            entries.push_back(get_u64(bytes, at));
        }
        return entries;
    }
} // namespace kaarne::AgentHost
