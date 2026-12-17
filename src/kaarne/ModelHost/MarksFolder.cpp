// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/MarksFolder.hpp"

#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Utf8Path.hpp"

#include <array>
#include <chrono>
#include <fstream>
#include <thread>
#include <utility>

// See MarksFolder.hpp. Every std::filesystem /
// stream call on a path inside <store>/kaarne is in this file, and each is preceded by fire() (the test seam).
namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::string_view kMarksDirName = "kaarne";

        thread_local MarksFsSeam* t_seam = nullptr;

        // Before EVERY filesystem call on a marks path. The returned error is ignored.
        void fire(MarksFsOp op, const fs::path& path)
        {
            if (t_seam != nullptr && *t_seam)
            {
                (void)(*t_seam)(MarksFsCall{op, path});
            }
        }

        // A folder, or a link/junction to one. A failed stat reads as "not a folder".
        [[nodiscard]] bool is_folder(const fs::path& path)
        {
            std::error_code ec;
            return fs::is_directory(path, ec) && !ec;
        }

        // One open; the bytes are read from the open handle (no further path call).
        [[nodiscard]] std::expected<std::string, std::string> read_bounded(const fs::path& path, std::uintmax_t cap)
        {
            fire(MarksFsOp::open_read, path);
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("cannot open " + utf8_string(path));
            }
            std::string text;
            std::array<char, 65536> buffer{};
            while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0)
            {
                text.append(buffer.data(), static_cast<std::size_t>(in.gcount()));
                if (text.size() > cap)
                {
                    return std::unexpected(utf8_string(path) + " is larger than the " + std::to_string(cap) + "-byte cap");
                }
                if (!in)
                {
                    break;
                }
            }
            if (in.bad())
            {
                return std::unexpected("cannot read " + utf8_string(path));
            }
            return text;
        }

        // A .tmp beside the target (no folder created), written and closed.
        [[nodiscard]] bool write_tmp(const fs::path& tmp, const std::string& text, std::string& error)
        {
            fire(MarksFsOp::open_write, tmp);
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                error = "cannot create " + utf8_string(tmp);
                return false;
            }
            out << text;
            out.close();
            if (!out)
            {
                error = "cannot write " + utf8_string(tmp);
                fire(MarksFsOp::remove, tmp);
                std::error_code rm_ec;
                fs::remove(tmp, rm_ec);
                return false;
            }
            return true;
        }
    } // namespace

    fs::path marks_dir(const fs::path& store)
    {
        return store / path_from_utf8(std::string(kMarksDirName));
    }

    std::string_view marks_fs_op_name(MarksFsOp op)
    {
        switch (op)
        {
        case MarksFsOp::stat: return "stat";
        case MarksFsOp::open_read: return "open_read";
        case MarksFsOp::open_write: return "open_write";
        case MarksFsOp::rename: return "rename";
        case MarksFsOp::remove: return "remove";
        case MarksFsOp::create_folder: return "create_folder";
        case MarksFsOp::list_open: return "list_open";
        case MarksFsOp::list_next: return "list_next";
        case MarksFsOp::inside_check: return "inside_check";
        }
        return "unknown";
    }

    ScopedMarksFsSeam::ScopedMarksFsSeam(MarksFsSeam seam) : seam_(std::move(seam)), previous_(t_seam)
    {
        t_seam = &seam_;
    }

    ScopedMarksFsSeam::~ScopedMarksFsSeam()
    {
        t_seam = previous_;
    }

    bool marks_path_exists(const fs::path& path)
    {
        fire(MarksFsOp::stat, path);
        std::error_code ec;
        const auto st = fs::symlink_status(path, ec);
        return !ec && st.type() != fs::file_type::not_found && st.type() != fs::file_type::none;
    }

    std::vector<fs::path> marks_dirs_for_read(const fs::path& store)
    {
        std::vector<fs::path> dirs;
        fs::path dir = marks_dir(store);
        fire(MarksFsOp::stat, dir);
        if (is_folder(dir))
        {
            dirs.push_back(std::move(dir));
        }
        return dirs;
    }

    std::vector<std::string> list_marks_folder(const fs::path& dir,
        const std::function<bool(const std::string& file, const fs::directory_entry& entry)>& wanted)
    {
        std::vector<std::string> names;
        fire(MarksFsOp::list_open, dir);
        std::error_code ec;
        fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        if (ec)
        {
            return names;
        }
        for (const fs::directory_iterator end; it != end;)
        {
            std::string file = utf8_string(it->path().filename());
            if (wanted(file, *it))
            {
                names.push_back(std::move(file));
            }
            fire(MarksFsOp::list_next, dir);
            it.increment(ec);
            if (ec)
            {
                break; // what was listed so far is read by name
            }
        }
        return names;
    }

    MarksFileRead read_marks_file(const fs::path& dir, const std::string& file, std::uintmax_t cap)
    {
        MarksFileRead result;
        result.path = dir / path_from_utf8(file);
        // The read FIRST: a test first, then a read, would call a file that is there throughout "absent" whenever the
        // test failed for another reason (Verifier 2 F2).
        auto text = read_bounded(result.path, cap);
        if (text)
        {
            result.kind = MarksFileRead::Kind::ok;
            result.text = std::move(*text);
            return result;
        }
        if (marks_path_exists(result.path))
        {
            result.kind = MarksFileRead::Kind::error;
            result.error = text.error();
            return result;
        }
        result.kind = MarksFileRead::Kind::absent; // removed by another process
        return result;
    }

    MarkRemoval remove_marks_file(const fs::path& dir, const std::string& file, const std::function<bool(const fs::path&)>& allowed,
        std::string& error)
    {
        const fs::path path = dir / path_from_utf8(file);
        if (!marks_path_exists(path))
        {
            return MarkRemoval::gone;
        }
        if (allowed)
        {
            fire(MarksFsOp::inside_check, path);
            if (!allowed(path))
            {
                error = utf8_string(path) + " is not inside the store -- not touched";
                return MarkRemoval::failed;
            }
        }
        fire(MarksFsOp::remove, path);
        std::error_code ec;
        const bool removed = fs::remove(path, ec); // a missing file (or folder): false, no ec
        if (ec)
        {
            error = "cannot remove " + utf8_string(path) + ": " + ec.message();
            return MarkRemoval::failed;
        }
        // false: it was there at the test and not at the removal -- another process removed it
        return removed ? MarkRemoval::removed : MarkRemoval::gone;
    }

    std::expected<fs::path, std::string> write_marks_file(const fs::path& store, const std::string& file, const std::string& text)
    {
        const fs::path dir = marks_dir(store);
        fire(MarksFsOp::create_folder, dir);
        std::error_code create_ec;
        fs::create_directories(dir, create_ec); // the writer's folder, created on first write
        const fs::path path = dir / path_from_utf8(file);
        const fs::path tmp = dir / path_from_utf8(file + "." + std::to_string(Platform::current_pid()) + ".tmp");
        std::string error;
        if (!write_tmp(tmp, text, error))
        {
            return std::unexpected(error);
        }
        // The rename is retried briefly like write_text_atomically's (a reader may hold the target open without delete
        // sharing for a moment).
        std::error_code ec;
        for (int round = 0; round < 3; ++round)
        {
            fire(MarksFsOp::rename, tmp);
            fs::rename(tmp, path, ec);
            if (!ec)
            {
                return path;
            }
            if (round < 2)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        error = "cannot rename " + utf8_string(tmp) + " to " + utf8_string(path) + ": " + ec.message();
        fire(MarksFsOp::remove, tmp);
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        return std::unexpected(error);
    }
} // namespace kaarne::ModelHost
