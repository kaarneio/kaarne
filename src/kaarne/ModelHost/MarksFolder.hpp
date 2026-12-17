// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// THE MODEL STORE'S MARKS FOLDER ().
// Kaarne's own files in a model store -- the cards <name>__<tag>.json and the deletion marks
// <name>__<tag>.delete-mark.json -- live in <store>/kaarne, and only there: that folder is read and written, no other.
// A file under any other folder of the store is not listed, not indexed and not reaped.
namespace kaarne::ModelHost
{
    // <store>/kaarne. The folder NAME is private to MarksFolder.cpp: every filesystem call on a path inside it is made by
    // the primitives at the end of this header (see "EVERY FILESYSTEM CALL ON A MARKS PATH").
    [[nodiscard]] std::filesystem::path marks_dir(const std::filesystem::path& store);

    // { <store>/kaarne } when it exists as a folder (a link to a folder counts), else empty. Never writes.
    [[nodiscard]] std::vector<std::filesystem::path> marks_dirs_for_read(const std::filesystem::path& store);

    // ---- A PATH LISTED, THEN USED -----------------------------------------------------------------------------------
    // Another process (a second `rm --cancel`, the model host's reaper tick, an `rm` that marks again) may remove or
    // rewrite a file between the moment a holder lists it and the moment it reads or removes it. The primitives below
    // report "nothing there" as "absent" / "gone", never as "removed" or "not marked".

    // Test seam: called at the named points below so that a case can act as the other process exactly there (empty =
    // nothing).
    using MarksRaceHook = std::function<void(std::string_view point)>;
    inline constexpr std::string_view kRaceListBefore = "list: before the folder is read";
    inline constexpr std::string_view kRaceCancelListed = "rm --cancel: marks listed, nothing removed yet";
    inline constexpr std::string_view kRaceReapListed = "reaper: marks listed, nothing acted on yet";
    inline constexpr std::string_view kRaceReapBeforeMarkRemove = "reaper: model handled, the mark not removed yet";

    // Writes `text` to <store>/kaarne/<file>, atomically (a sibling .tmp, then a rename). <store>/kaarne is created when
    // missing. Returns the path written, or the error.
    [[nodiscard]] std::expected<std::filesystem::path, std::string> write_marks_file(
        const std::filesystem::path& store, const std::string& file, const std::string& text);

    // ---- EVERY FILESYSTEM CALL ON A MARKS PATH (Verifier 2 F2/F3, fix2) ------------------------------
    // The functions of this header are the only code that touches a path inside the marks folder (MarksFolder.cpp; no
    // other file names the folder). A read is made FIRST, and only when it fails is the path tested (read_marks_file), so
    // a file that exists throughout is never reported absent. Each call goes through the test seam below first.
    // A new marks-path call belongs in MarksFolder.cpp behind fire(); a holder elsewhere takes a primitive.
    enum class MarksFsOp
    {
        stat,          // symlink_status / status of a marks path
        open_read,     // open + bounded read of a file
        open_write,    // create + write + close of a .tmp file
        rename,        // a .tmp onto its file
        remove,        // one file
        create_folder, // <store>/kaarne, by a writer
        list_open,     // a directory listing starts
        list_next,     // the listing advances
        inside_check,  // the reaper's containment check (resolves the path)
    };
    [[nodiscard]] std::string_view marks_fs_op_name(MarksFsOp op);
    struct MarksFsCall
    {
        MarksFsOp op;
        const std::filesystem::path& path;
    };
    // Called before every filesystem call on a marks path, on the installing thread only (none in the product). The
    // returned error is ignored.
    using MarksFsSeam = std::function<std::error_code(const MarksFsCall&)>;
    class ScopedMarksFsSeam
    {
    public:
        explicit ScopedMarksFsSeam(MarksFsSeam seam);
        ~ScopedMarksFsSeam();
        ScopedMarksFsSeam(const ScopedMarksFsSeam&) = delete;
        ScopedMarksFsSeam& operator=(const ScopedMarksFsSeam&) = delete;

    private:
        MarksFsSeam seam_;
        MarksFsSeam* previous_ = nullptr;
    };

    // Does anything (a file, a folder, a dangling link) take this marks path now? One stat.
    [[nodiscard]] bool marks_path_exists(const std::filesystem::path& path);

    // The names in the marks folder `dir` that `wanted` accepts (given the entry as the listing reports it -- no extra
    // call). A folder that is not there lists nothing; a listing cut short lists what it got.
    [[nodiscard]] std::vector<std::string> list_marks_folder(const std::filesystem::path& dir,
        const std::function<bool(const std::string& file, const std::filesystem::directory_entry& entry)>& wanted);

    struct MarksFileRead
    {
        enum class Kind
        {
            ok,     // `text` was read at `path`
            absent, // not there: removed (by another process)
            error,  // the file is there (at `path`) and cannot be read: `error`
        };
        Kind kind = Kind::absent;
        std::filesystem::path path;
        std::string text;
        std::string error;
    };
    // Reads <dir>/<file> (at most `cap` bytes): the read first; on failure the path is tested. Never "absent" for a file
    // that exists throughout.
    [[nodiscard]] MarksFileRead read_marks_file(const std::filesystem::path& dir, const std::string& file, std::uintmax_t cap);

    enum class MarkRemoval
    {
        removed, // a file was removed
        gone,    // not there: another process removed it
        failed,  // `error`
    };
    // Removes <dir>/<file>. `allowed` (empty = no check) is asked about the path right before it is removed; false fails
    // the removal ("is not inside the store -- not touched"). "removed" only when a file was removed.
    [[nodiscard]] MarkRemoval remove_marks_file(const std::filesystem::path& dir, const std::string& file,
        const std::function<bool(const std::filesystem::path&)>& allowed, std::string& error);
} // namespace kaarne::ModelHost
