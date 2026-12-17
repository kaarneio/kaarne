// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Paths -- path rules and owner-only file creation, the OS-specific half of a few jobs that
// used to be copy-pasted behind #ifdef _WIN32 (see Platform/README.md).
//
// path_key / path_key_fold_ascii: ONE comparison-key rule. NTFS is case-insensitive, so on Windows two
// spellings of a path must compare equal; on POSIX they are different files. Callers build a key with
// path_key() and compare keys; they never `#ifdef` a tolower loop of their own again. The fold is
// ASCII-only on purpose (locale-independent; a non-ASCII UTF-8 byte is never in a-z/A-Z and passes
// through unchanged) -- exactly what every previous copy did.
//
// self_exe: this process's own executable path (GetModuleFileNameW / /proc/self/exe), without the
// MAX_PATH ceiling the old call sites had. Empty on any failure.
//
// join_path_list / path_list_separator: the PATH-style joiner. ';' on Windows, ':' elsewhere. This is
// the fix for SCCACHE_BASEDIRS, which was joined with ';' unconditionally while CMake splits it on ':' off
// Windows.
//
// Secret files: write_secret_file / create_private_file_if_missing / ensure_private_dir create
// with 0600 / 0600 / 0700 on POSIX; on Windows they are an honest no-op wrapper over the default
// (profile) ACL -- behaviour identical to a plain ofstream / create_directories. check_private returns a
// human warning text when a POSIX file or directory is accessible to group/other, nullopt otherwise
// (always nullopt on Windows). Nothing here refuses anything: warning is the policy owner's call.

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace kaarne::Platform
{
    // --- case rule ---------------------------------------------------------------------------------
    // The Windows rule, callable on any OS (so both rules are unit-testable everywhere): ASCII A-Z
    // folded to lower case, every other byte untouched.
    [[nodiscard]] std::string path_key_fold_ascii(std::string text);

    // The rule for THIS platform: Windows folds (path_key_fold_ascii), POSIX is the identity.
    [[nodiscard]] std::string path_key(std::string text);

    // --- own exe -----------------------------------------------------------------------------------
    [[nodiscard]] std::filesystem::path self_exe();

    // The running executable's debug identity, "<pdb file name> guid=<32 hex> age=<n>": the CodeView (RSDS) record
    // of the loaded image, i.e. what a debugger needs to pick the PDB of exactly this build (the
    // hang-dump log line). Reads the image already in memory: no file access, no symbol load, cannot block.
    // Empty when the image carries no such record, and on POSIX.
    [[nodiscard]] std::string self_module_identity();

    // --- PATH-style lists --------------------------------------------------------------------------
    [[nodiscard]] char path_list_separator(); // ';' on Windows, ':' on POSIX

    // The environment variable naming the user's home: USERPROFILE on Windows, HOME on POSIX.
    [[nodiscard]] const char* user_home_env_var() noexcept;
    // Joins `parts` with `separator`; skips nothing (callers pass what they mean to emit).
    [[nodiscard]] std::string join_path_list(const std::vector<std::string>& parts, char separator);

    // --- temp directory ----------------------------------------------------------------------------
    // The environment variables a child process reads its temp directory from, i.e. the names to set when a
    // caller moves a child's temp somewhere else (the build tool's per-job test scratch).
    // Windows: TEMP, TMP (GetTempPath). POSIX: TEMP, TMP and TMPDIR -- TMPDIR is the one POSIX programs and
    // std::filesystem::temp_directory_path() actually read; TEMP/TMP stay for tools that look at those.
    [[nodiscard]] std::vector<std::string> temp_dir_env_names();

    // --- secrets -----------------------------------------------------------------------------------
    struct FileError
    {
        enum class Stage
        {
            open,
            write,
        };
        Stage stage = Stage::open;
        std::string message;
    };

    // Creates/truncates `path` and writes `bytes` (binary). POSIX: created 0600 (an existing file keeps
    // its mode -- check_private reports it). The parent directory must already exist.
    [[nodiscard]] std::expected<void, FileError> write_secret_file(const std::filesystem::path& path, std::string_view bytes);

    // POSIX: creates an empty 0600 file when `path` does not exist (never touches an existing file).
    // Windows: no-op. For files another library will open later (the SQLite database) so that the
    // library's own create does not pick the umask default.
    void create_private_file_if_missing(const std::filesystem::path& path);

    // create_directories(path); POSIX: every directory THIS call creates is 0700 (existing directories
    // are left alone). Windows: plain create_directories. Returns the creation's error_code.
    [[nodiscard]] std::error_code ensure_private_dir(const std::filesystem::path& path);

    // POSIX: text such as "<path> is accessible by group/other (mode 0644) ..." when any group/other
    // permission bit is set on an existing file or directory; nullopt when private, missing, or on
    // Windows.
    [[nodiscard]] std::optional<std::string> check_private(const std::filesystem::path& path);

    // --- directory in use ---------------------------------------------------------------------------
    // Windows: true when `dir` itself is held open by
    // another handle WITHOUT FILE_SHARE_DELETE -- what a process's current directory does, and why a
    // recursive delete can empty such a folder but never remove it. One probe: open `dir` for DELETE with
    // full sharing (not following a reparse point) and see ERROR_SHARING_VIOLATION; the probe's handle is
    // closed at once. false when free, missing, or not tellable (access denied, ...). POSIX: always false
    // (a process's cwd never stops a delete there).
    [[nodiscard]] bool directory_held_open(const std::filesystem::path& dir);
} // namespace kaarne::Platform
