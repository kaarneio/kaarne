// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AgentHost/Spool.hpp"

#include <algorithm>
#include <cstdio>
#include <system_error>
#include <utility>

namespace kaarne::AgentHost
{
    namespace
    {
        [[nodiscard]] bool is_segment_name(std::string_view name, std::string_view session_id, std::string_view ext)
        {
            const std::size_t expected = session_id.size() + 1 + 16 + 1 + ext.size();
            if (name.size() != expected || !name.starts_with(session_id) || name[session_id.size()] != '.')
            {
                return false;
            }
            const std::string_view hex = name.substr(session_id.size() + 1, 16);
            if (!std::all_of(hex.begin(), hex.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            {
                return false;
            }
            return name[session_id.size() + 17] == '.' && name.substr(session_id.size() + 18) == ext;
        }
    } // namespace

    std::string Spool::segment_file_name(std::string_view session_id, std::uint64_t base, std::string_view ext)
    {
        char hex[17] = {};
        std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(base));
        std::string name(session_id);
        name += '.';
        name += hex;
        name += '.';
        name += ext;
        return name;
    }

    std::expected<std::unique_ptr<Spool>, std::string> Spool::create(SpoolOptions options)
    {
        if (options.session_id.empty() || options.index_file_name.empty() || options.segment_bytes == 0)
        {
            return std::unexpected(std::string("spool options incomplete"));
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(options.dir, ec))
        {
            return std::unexpected("spool directory does not exist: " + options.dir.string());
        }
        for (std::filesystem::directory_iterator it(options.dir, ec), end; !ec && it != end; it.increment(ec))
        {
            const std::string name = it->path().filename().string();
            if (name == options.index_file_name || is_segment_name(name, options.session_id, options.segment_ext))
            {
                return std::unexpected("spool already exists: " + it->path().string());
            }
        }
        if (ec)
        {
            return std::unexpected("cannot list spool directory " + options.dir.string() + ": " + ec.message());
        }
        auto index = SpoolIndex::create(options.dir / options.index_file_name);
        if (!index)
        {
            return std::unexpected(index.error());
        }
        std::unique_ptr<Spool> spool(new Spool());
        spool->scanner_ = std::make_unique<DelimiterScanner>(options.delimiter);
        spool->options_ = std::move(options);
        spool->index_ = std::move(*index);
        return spool;
    }

    Spool::~Spool()
    {
        if (active_.is_open())
        {
            active_.close();
        }
        index_.close();
    }

    std::uint64_t Spool::base() const
    {
        return segments_.empty() ? end_ : segments_.front().base;
    }

    std::expected<void, std::string> Spool::open_new_segment()
    {
        Segment segment;
        segment.base = end_;
        segment.path = options_.dir / segment_file_name(options_.session_id, end_, options_.segment_ext);
        active_.open(segment.path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!active_)
        {
            active_.clear();
            return std::unexpected("cannot create spool segment " + segment.path.string());
        }
        segments_.push_back(std::move(segment));
        return {};
    }

    std::expected<void, std::string> Spool::append(std::string_view bytes)
    {
        if (bytes.empty())
        {
            return {};
        }
        std::vector<std::uint64_t> hits;
        scanner_->scan(bytes, end_, hits);
        while (!bytes.empty())
        {
            if (!active_.is_open() || segments_.empty() || segments_.back().size >= options_.segment_bytes)
            {
                if (active_.is_open())
                {
                    active_.close();
                }
                if (auto opened = open_new_segment(); !opened)
                {
                    return opened;
                }
            }
            Segment& segment = segments_.back();
            const std::size_t room = static_cast<std::size_t>(options_.segment_bytes - segment.size);
            const std::size_t take = std::min(room, bytes.size());
            active_.write(bytes.data(), static_cast<std::streamsize>(take));
            active_.flush();
            if (!active_)
            {
                active_.clear();
                return std::unexpected("spool write failed: " + segment.path.string());
            }
            segment.size += take;
            end_ += take;
            bytes.remove_prefix(take);
        }
        return index_.append(hits);
    }

    bool Spool::valid_read_offset(std::uint64_t offset) const
    {
        if (offset == end_)
        {
            return true;
        }
        if (offset < base() || offset > end_)
        {
            return false;
        }
        return offset == 0 || index_.contains(offset);
    }

    std::expected<std::string, std::string> Spool::read(std::uint64_t offset, std::size_t max_bytes) const
    {
        if (offset < base() || offset > end_)
        {
            return std::unexpected("read offset outside the retained spool");
        }
        std::string out;
        std::uint64_t at = offset;
        for (const Segment& segment : segments_)
        {
            if (out.size() >= max_bytes)
            {
                break;
            }
            const std::uint64_t seg_end = segment.base + segment.size;
            if (at >= seg_end)
            {
                continue;
            }
            const std::uint64_t within = at - segment.base;
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(segment.size - within, max_bytes - out.size()));
            std::ifstream in(segment.path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("cannot open spool segment " + segment.path.string());
            }
            in.seekg(static_cast<std::streamoff>(within));
            const std::size_t before = out.size();
            out.resize(before + want);
            in.read(out.data() + before, static_cast<std::streamsize>(want));
            const auto got = static_cast<std::size_t>(in.gcount());
            out.resize(before + got);
            at += got;
            if (got < want)
            {
                return std::unexpected("short read from spool segment " + segment.path.string());
            }
        }
        return out;
    }

    void Spool::retry_pending_deletes()
    {
        std::vector<std::filesystem::path> still;
        for (const auto& path : pending_deletes_)
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (ec && std::filesystem::exists(path))
            {
                still.push_back(path);
            }
        }
        pending_deletes_ = std::move(still);
    }

    Spool::AckResult Spool::ack(std::uint64_t offset)
    {
        AckResult result;
        acked_ = std::max(acked_, std::min(offset, end_));
        result.acked = acked_;
        retry_pending_deletes();
        while (!segments_.empty() && segments_.front().base + segments_.front().size <= acked_)
        {
            const bool is_active = segments_.size() == 1 && active_.is_open();
            if (is_active)
            {
                active_.close();
            }
            std::error_code ec;
            std::filesystem::remove(segments_.front().path, ec);
            if (ec)
            {
                pending_deletes_.push_back(segments_.front().path);
                result.warning = "could not delete " + segments_.front().path.string() + " (" + ec.message() + "); will retry";
            }
            segments_.erase(segments_.begin());
            ++result.segments_deleted;
        }
        if (result.segments_deleted > 0)
        {
            auto dropped = index_.drop_below(base());
            if (dropped)
            {
                result.index_entries_dropped = *dropped;
            }
            else
            {
                result.warning = dropped.error();
            }
        }
        return result;
    }

    bool Spool::remove_all()
    {
        if (active_.is_open())
        {
            active_.close();
        }
        bool ok = true;
        for (const Segment& segment : segments_)
        {
            std::error_code ec;
            std::filesystem::remove(segment.path, ec);
            ok = ok && !ec;
        }
        segments_.clear();
        retry_pending_deletes();
        ok = ok && pending_deletes_.empty();
        ok = index_.remove() && ok;
        return ok;
    }

    std::vector<std::filesystem::path> Spool::segment_paths() const
    {
        std::vector<std::filesystem::path> paths;
        for (const Segment& segment : segments_)
        {
            paths.push_back(segment.path);
        }
        return paths;
    }
} // namespace kaarne::AgentHost
