// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// BRAND SEAM -- the ONE place that names the product. Every other file consumes
// these constants; nothing else spells the product name, a prefix or a key on its own.
//
// ENV READS. `brand_env("HOME")` reads KAARNE_HOME and nothing else (set-but-empty counts as set). kaarne::getenv_string
// (Env.hpp) routes any name carrying KAARNE_ here, so a name that arrives in a variable cannot bypass the seam. A read
// does no I/O and takes no lock, so it is safe on a request thread under dispatch_mutex_ (Storage/LockTrace reads its
// threshold on every call). A line names variables only, never a value (secrets live in this environment).
//
// CHILD ENVIRONMENTS. An override or a removal on a brand name is applied to its KAARNE_ spelling
// (brand_child_env, applied by both AgentProcess environment builders).
//
// STATIC INITIALISATION. Safe before main and after it: the seam holds no state.

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne
{
    namespace Brand
    {
        inline constexpr std::string_view kProductName = "kaarne";
        // The command a person is told to type, or that heads a console message: "<kProductName> <rest>" ("kaarne --stop
        // --port 8780"). Every usage line, typed-command hint and `<command>: ...` message prefix a person reads is built
        // with this, never with a literal program name. Log headers and StopLog labels are built with it too (no
        // program parses them); a string a program parses changes only together with its reader. `rest` may be empty only
        // for the bare command name, which then ends in a space.
        [[nodiscard]] std::string brand_command(std::string_view rest);

        // Executable stems (no extension; a platform adds its own). One name each.
        inline constexpr std::string_view kBinaryName = "kaarne";
        inline constexpr std::string_view kAgentHostBinaryName = "kaarne-agent-host";
        inline constexpr std::string_view kDesktopBinaryName = "kaarne-desktop";
        // The test binary.
        inline constexpr std::string_view kTestBinaryName = "kaarne_tests";
        // Every file name of the desktop shell. Either extension on any OS: the callers carry no OS #ifdef (desktop/src-tauri
        // builds kaarne-desktop).
        inline constexpr std::array<std::string_view, 2> kDesktopShellFileNames = {"kaarne-desktop.exe", "kaarne-desktop"};
        // The two sibling programs. One name each, and
        // resolve_program_file (below) knows that name only.
        inline constexpr std::string_view kIndexBinaryName = "kaarne-index";
        inline constexpr std::string_view kInterruptHelperBinaryName = "kaarne-interrupt-helper";

        // Home and project directory names (HomeMigration.hpp owns the defaults).
        inline constexpr std::string_view kHomeDirName = ".kaarne";
        inline constexpr std::string_view kDatabaseFileName = "kaarne.db";

        inline constexpr std::string_view kEnvPrefix = "KAARNE_";

        // The MCP server key, which is also the mcp__<key>__ tool prefix.
        inline constexpr std::string_view kNewMcpConfigKey = "kaarne";
        inline constexpr std::string_view kMcpConfigKey = kNewMcpConfigKey;

        // Branch prefixes. A reaper never deletes by prefix alone.
        // kActiveBranchPrefix is what a CREATOR uses (worktree_branch_name, lane_create); every RECOGNISER reads kBranchPrefix
        // only. Nothing selects a branch to change or delete by its prefix.
        inline constexpr std::string_view kBranchPrefix = "kaarne/";
        inline constexpr std::string_view kActiveBranchPrefix = kBranchPrefix;

        // What follows the one recognised prefix (kaarne/) in a SHORT branch name ("kaarne/x" -> "x"); empty for any other name
        // and for a bare prefix. Case-sensitive, as git refs are. Recognition only: a recognised prefix never authorises a
        // delete.
        [[nodiscard]] constexpr std::string_view branch_name_after_prefix(std::string_view name)
        {
            if (name.starts_with(kBranchPrefix))
            {
                return name.substr(kBranchPrefix.size());
            }
            return {};
        }
    } // namespace Brand

    // BINARY NAMES. Compared by file name, ASCII case-insensitive, an extension of ".exe" optional. One name each
    // -- the build makes no old-named link any more, so these recognise the new spelling only (the twin lookup and
    // the old-name deprecation line are gone).

    // True when `file_name` (a bare name; a directory part is ignored) is the test binary, kaarne_tests[.exe].
    [[nodiscard]] bool is_test_binary_name(std::string_view file_name);

    // True when `file_name` is the main binary, kaarne[.exe].
    [[nodiscard]] bool is_main_binary_name(std::string_view file_name);

    // One sibling program by its file stem (no extension). The old stem is gone; a file under the old
    // name is not this program.
    struct ProgramStems
    {
        std::string_view stem;
    };
    inline constexpr ProgramStems kIndexProgram{Brand::kIndexBinaryName};
    inline constexpr ProgramStems kInterruptHelperProgram{Brand::kInterruptHelperBinaryName};

    enum class ProgramFileFound
    {
        new_name, // <stem><suffix> is there
        nothing,  // it is not: `path` is empty
    };

    struct ProgramFile
    {
        ProgramFileFound found = ProgramFileFound::nothing;
        std::filesystem::path path; // <dir>/<the found file name>; empty when nothing was found

        [[nodiscard]] bool exists() const { return found != ProgramFileFound::nothing; }
    };

    // Which file of `program` lies in `dir`: <stem><suffix> when it is a regular file (a hard link, or a symlink to a regular
    // file, counts), else nothing -- an old-named file beside it is never found. `suffix` is the platform's executable
    // extension (".exe" or ""). Reads the file system only (no environment, no own path): every reader of the two programs
    // passes its own directory -- the daemon's, the doctor's exe directory, a test's scratch folder.
    [[nodiscard]] ProgramFile resolve_program_file(const std::filesystem::path& dir, ProgramStems program, std::string_view suffix);

    // TOOL NAMES. The harness names a tool mcp__<config key>__<tool>, so everything below derives from the
    // constants above. Text that a person or a model reads uses the active key only. Every LIVE
    // recogniser below (a config key, a tool name, a hook) takes the active key only, a stored row included.

    // "mcp__<key>__<tool>" under the active key.
    [[nodiscard]] std::string mcp_tool_name(std::string_view tool);

    // The active prefix alone, "mcp__<key>__", and the same for an explicit key.
    [[nodiscard]] std::string mcp_tool_prefix();
    [[nodiscard]] std::string mcp_tool_prefix_for(std::string_view key);

    // `<tool>` when `name` is mcp__<active key>__<tool> with a non-empty tool; nullopt for anything else.
    [[nodiscard]] std::optional<std::string_view> bare_mcp_tool_name(std::string_view name);

    // True for the active server key only.
    [[nodiscard]] bool is_mcp_config_key(std::string_view key);

    // True for the tool under the active key, exact tool match. A live name; a stored row: is_mcp_tool_in_history.
    [[nodiscard]] bool is_mcp_tool(std::string_view name, std::string_view tool);

    // A STORED tool_call row: recognised under the active key only, exactly as a live name is (same answer as is_mcp_tool).
    // A row written under any other key is not recognised.
    [[nodiscard]] bool is_mcp_tool_in_history(std::string_view name, std::string_view tool);

    // Replaces every {{mcp_tool_prefix}} in fixed source text with the active prefix: the same placeholder the prompt macro
    // of that name expands (PromptMacros), for text that never goes through the macro engine (a tool description, a nudge).
    [[nodiscard]] std::string expand_mcp_tool_prefix(std::string_view text);

    // Reads KAARNE_<X>, see ENV READS above. `name_without_prefix` is the bare suffix ("HOME"); a full KAARNE_ name is
    // accepted too and means the same variable.
    [[nodiscard]] std::optional<std::string> brand_env(std::string_view name_without_prefix);

    // True when `name` carries KAARNE_ under this OS's name comparison (Windows: ASCII case-insensitive).
    [[nodiscard]] bool is_brand_env_name(std::string_view name);

    // The KAARNE_<X> spelling of `name` (a bare suffix or a full KAARNE_ name; upper case on Windows, where names compare
    // without case).
    [[nodiscard]] std::string brand_env_new_name(std::string_view name);

    // The spelling of `name` a message should name when it tells someone about a variable that is set ("X is set and
    // overrides ...", "X=... refused"): the KAARNE_ one, the only spelling that is read.
    [[nodiscard]] std::string brand_env_set_name(std::string_view name);

    // CHILD ENVIRONMENTS above, as a pure function over one spawn's inputs. Removals still apply after overrides in the
    // spawner, so a name listed in both stays absent.
    struct BrandChildEnv
    {
        std::vector<std::pair<std::string, std::string>> overrides;
        std::vector<std::string> removals;
    };
    [[nodiscard]] BrandChildEnv brand_child_env(
        const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::vector<std::string>& env_removals);
} // namespace kaarne
