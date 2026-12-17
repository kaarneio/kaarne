// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/Brand.hpp"

#include <nlohmann/json.hpp>

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Platform/Paths.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne
{
    namespace
    {
        // Backs daemon_sidecar_read_
        // attempts_for_tests() below; see that declaration's own comment
        // (KaarneInitMcpJson.hpp) for why this exists and what it counts.
        std::atomic<std::size_t> g_daemon_sidecar_read_attempts{0};
        // Shared read-merge-write skeleton: loads `mcp_json_path` (an
        // empty object standing in for "file doesn't exist yet"), refuses
        // to touch it if it exists but isn't valid JSON, and hands back a
        // `mcpServers.<key>` object ready for the caller to patch just the
        // one or two fields its role cares about — everything else in the
        // document, and every other field already on the Kaarne entry
        // itself, survives untouched.
        [[nodiscard]] std::expected<nlohmann::json, std::string> load_mcp_json(const std::string& mcp_json_path)
        {
            nlohmann::json config = nlohmann::json::object();
            if (std::filesystem::exists(mcp_json_path))
            {
                std::ifstream in(mcp_json_path, std::ios::binary);
                std::ostringstream buffer;
                buffer << in.rdbuf();
                config = nlohmann::json::parse(buffer.str(), nullptr, false);
                if (config.is_discarded())
                {
                    return std::unexpected(mcp_json_path + " exists but is not valid JSON — not touching it");
                }
            }
            if (!config.contains("mcpServers") || !config.at("mcpServers").is_object())
            {
                config["mcpServers"] = nlohmann::json::object();
            }
            return config;
        }

        [[nodiscard]] std::expected<void, std::string> write_mcp_json(const std::string& mcp_json_path, const nlohmann::json& config)
        {
            std::ofstream out(mcp_json_path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return std::unexpected("could not write " + mcp_json_path);
            }
            out << config.dump(2) << "\n";
            return {};
        }

        // write_daemon_sidecar below
        // used to truncate-write `daemon.json` in place; a boot-time
        // backfill can now be writing dozens of these in a tight loop
        // (HttpServer.cpp), and a reader (a nested Server::create racing
        // that same write) must never be able to open a torn/partial file.
        // Same `<real-name>.kaarne-tmp-<random>-<seq>` convention Worktree.
        // cpp's own make_unique_kaarne_tmp_path uses for its CMakeCache.txt/
        // CMakeUserPresets.json rewrites (not shared code — this file has
        // no dependency on Orchestrator/ worth introducing for one
        // function) — a random 64-bit suffix plus a per-process monotonic
        // counter makes collision between two concurrent callers targeting
        // the SAME real path effectively impossible, and harmless even if
        // it somehow happened (the loser's create_directories/ofstream
        // just targets a different, still-unique name). An orphaned temp
        // file left behind by a crash mid-write is inert clutter, never
        // read by anything (Server::create only ever opens a file literally
        // named `daemon.json`).
        [[nodiscard]] std::filesystem::path make_unique_sidecar_tmp_path(const std::filesystem::path& real_path)
        {
            static std::atomic<std::uint64_t> counter{0};
            std::random_device rd;
            const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
            std::ostringstream name;
            name << real_path.filename().string() << ".kaarne-tmp-" << rd() << "-" << seq;
            return real_path.parent_path() / name.str();
        }

        // The one Kaarne server entry of `servers`, under the active key. `fresh` is used only when the key holds no
        // object.
        [[nodiscard]] nlohmann::json& kaarne_server_entry(nlohmann::json& servers, nlohmann::json fresh)
        {
            const std::string active(Brand::kMcpConfigKey);
            if (!servers.contains(active) || !servers.at(active).is_object())
            {
                servers[active] = std::move(fresh);
            }
            return servers.at(active);
        }
    } // namespace

    std::expected<void, std::string> write_mcp_json_stdio(
        const std::string& mcp_json_path, const std::string& project_root, const std::string& command, const std::string& repo_root)
    {
        auto loaded = load_mcp_json(mcp_json_path);
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        auto& config = *loaded;
        auto& servers = config.at("mcpServers");
        auto& kaarne_entry = kaarne_server_entry(
            servers, nlohmann::json{{"type", "stdio"}, {"command", command}, {"args", nlohmann::json::array()}});
        if (!kaarne_entry.contains("env") || !kaarne_entry.at("env").is_object())
        {
            kaarne_entry["env"] = nlohmann::json::object();
        }
        auto& env = kaarne_entry.at("env");
        env[std::string(Brand::kEnvPrefix) + "PROJECT_ROOT"] = project_root;
        // An empty repo_root neither writes nor clears the key.
        if (!repo_root.empty())
        {
            env[std::string(Brand::kEnvPrefix) + "REPO_ROOT"] = repo_root;
        }
        // Deliberately NOT where the daemon
        // coordinates go; see write_daemon_sidecar's own doc comment
        // for why.

        return write_mcp_json(mcp_json_path, config);
    }

    McpJsonStdioRoots read_mcp_json_stdio_roots(const std::string& mcp_json_path)
    {
        McpJsonStdioRoots roots;
        std::error_code ec;
        if (!std::filesystem::exists(mcp_json_path, ec))
        {
            return roots;
        }
        auto loaded = load_mcp_json(mcp_json_path);
        if (!loaded)
        {
            return roots;
        }
        const auto& servers = loaded->at("mcpServers");
        const nlohmann::json* entry = nullptr;
        if (const auto hit = servers.find(std::string(Brand::kMcpConfigKey)); hit != servers.end() && hit->is_object())
        {
            entry = &*hit;
        }
        if (entry == nullptr || !entry->contains("env") || !entry->at("env").is_object())
        {
            return roots;
        }
        const auto& env = entry->at("env");
        const auto value_of = [&env](std::string_view suffix) {
            const auto hit = env.find(std::string(Brand::kEnvPrefix) + std::string(suffix));
            return hit != env.end() && hit->is_string() ? hit->get<std::string>() : std::string();
        };
        roots.project_root = value_of("PROJECT_ROOT");
        roots.repo_root = value_of("REPO_ROOT");
        return roots;
    }

    namespace
    {
        // The shared
        // create-dir / (optionally) merge / atomic-rename body behind BOTH
        // write_daemon_sidecar (`<dir>/.kaarne/daemon.json`, merge) and
        // write_home_daemon_sidecar (`<kaarne_home>/daemon.json`, NO merge:
        // the daemon fully owns that file, so no stale field from a prior
        // author -- a foreign primary_checkout_root, say -- may survive).
        // `dir` is the directory that will HOLD `daemon.json`.
        [[nodiscard]] std::expected<void, std::string> write_daemon_sidecar_file(
            const std::filesystem::path& dir, const std::string& daemon_url, const std::string& daemon_token,
            const std::string& primary_checkout_root, bool merge_existing)
        {
            // The directory is created owner-only (0700) on POSIX when this call creates it; Windows
            // keeps the profile ACL (Platform::ensure_private_dir is a plain create_directories there).
            const std::error_code ec = Platform::ensure_private_dir(dir);
            if (ec)
            {
                return std::unexpected("write_daemon_sidecar: could not create " + dir.string() + ": " + ec.message());
            }

            // Merge onto whatever this sidecar already says, rather than the
            // old blind truncate-write, so a caller that only knows ONE of the
            // three fields (e.g. ApiRoutes.cpp's quick-chat launch site, which
            // writes `primary_checkout_root` alone right after
            // ensure_quick_chat_scratch_dir's own daemon_url/daemon_token
            // write) never erases a field a DIFFERENT call already wrote for
            // this same directory. Every one of this function's pre-existing
            // callers always passes daemon_url+daemon_token together (or
            // neither — the guard above), so this is a no-op behavior change
            // for all of them: the fields they DO pass still win outright, same
            // as the old unconditional overwrite. Best-effort: an unreadable or
            // malformed existing file is treated the same as "nothing there
            // yet" (matches read_daemon_sidecar's own tolerance), never a
            // reason to refuse this write. `merge_existing=false` (the home
            // sidecar) skips the read entirely: a full overwrite.
            nlohmann::json sidecar = nlohmann::json::object();
            if (merge_existing)
            {
                std::ifstream existing(dir / "daemon.json", std::ios::binary);
                if (existing)
                {
                    std::ostringstream buffer;
                    buffer << existing.rdbuf();
                    auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
                    if (!parsed.is_discarded() && parsed.is_object())
                    {
                        sidecar = parsed;
                    }
                }
            }
            if (!daemon_url.empty())
            {
                sidecar["daemon_url"] = daemon_url;
            }
            if (!daemon_token.empty())
            {
                sidecar["daemon_token"] = daemon_token;
            }
            if (!primary_checkout_root.empty())
            {
                sidecar["primary_checkout_root"] = primary_checkout_root;
            }
            // Temp file + atomic rename
            // in place of the old direct truncate-write: see make_unique_
            // sidecar_tmp_path's own comment above for the full "why now"
            // (a boot-time backfill can write many of these back-to-back).
            // std::filesystem::rename is atomic on both NTFS and POSIX
            // filesystems, so a reader (Server::create, racing this write from
            // another process) always sees either the complete OLD file or the
            // complete NEW one, never a torn/partial write. Every failure mode
            // (can't open the temp file, a write error, a failed rename)
            // best-effort removes the temp file and returns an error; the real
            // `daemon.json` is left completely untouched on any failure.
            const std::filesystem::path real_path = dir / "daemon.json";
            const std::filesystem::path tmp_path = make_unique_sidecar_tmp_path(real_path);
            // The token lives in this file -- created 0600 on POSIX (rename keeps the mode, so a
            // looser pre-existing file is replaced by a private one); Windows: default profile ACL.
            {
                const auto written = Platform::write_secret_file(tmp_path, sidecar.dump(2) + "\n");
                if (!written)
                {
                    if (written.error().stage == Platform::FileError::Stage::open)
                    {
                        return std::unexpected("write_daemon_sidecar: could not write " + tmp_path.string());
                    }
                    std::error_code remove_ec;
                    std::filesystem::remove(tmp_path, remove_ec);
                    return std::unexpected("write_daemon_sidecar: write failed for " + tmp_path.string());
                }
            }
            std::error_code rename_ec;
            std::filesystem::rename(tmp_path, real_path, rename_ec);
            if (rename_ec)
            {
                std::error_code remove_ec;
                std::filesystem::remove(tmp_path, remove_ec);
                return std::unexpected(
                    "write_daemon_sidecar: could not rename into place " + real_path.string() + ": " + rename_ec.message());
            }
            return {};
        }
    } // namespace

    namespace
    {
        std::mutex g_codex_approved_tools_mutex;
        std::vector<std::string>& codex_approved_tools_storage()
        {
            static std::vector<std::string> names;
            return names;
        }

        std::string_view trim_view(std::string_view v)
        {
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r' || v.front() == '\n'))
                v.remove_prefix(1);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r' || v.back() == '\n'))
                v.remove_suffix(1);
            return v;
        }

        // Net open-bracket count of a TOML line, ignoring quoted strings and
        // trailing comments: lets a multi-line array value be carried or
        // skipped as one unit.
        int bracket_delta(std::string_view line)
        {
            int depth = 0;
            char quote = 0;
            for (std::size_t i = 0; i < line.size(); ++i)
            {
                const char ch = line[i];
                if (quote)
                {
                    if (quote == '"' && ch == '\\')
                    {
                        ++i;
                        continue;
                    }
                    if (ch == quote) quote = 0;
                    continue;
                }
                if (ch == '"' || ch == '\'') quote = ch;
                else if (ch == '#') break;
                else if (ch == '[') ++depth;
                else if (ch == ']') --depth;
            }
            return depth;
        }

        std::string_view toml_key_of(std::string_view line)
        {
            const auto eq = line.find('=');
            if (eq == std::string_view::npos) return {};
            auto key = trim_view(line.substr(0, eq));
            if (key.size() >= 2 && (key.front() == '"' || key.front() == '\'') && key.back() == key.front())
                key = key.substr(1, key.size() - 2);
            return key;
        }

        std::string toml_key_text(std::string_view name)
        {
            bool bare = !name.empty();
            for (char ch : name)
                if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') bare = false;
            return bare ? std::string(name) : "\"" + std::string(name) + "\"";
        }

        struct KaarneTable
        {
            std::string name;               // e.g. "mcp_servers.<key>.tools.session"
            std::vector<std::string> lines; // body lines this writer does not own, each with its newline
        };
    } // namespace

    void set_codex_approved_tool_names(std::vector<std::string> names)
    {
        std::lock_guard lock(g_codex_approved_tools_mutex);
        codex_approved_tools_storage() = std::move(names);
    }

    std::vector<std::string> codex_approved_tool_names()
    {
        std::lock_guard lock(g_codex_approved_tools_mutex);
        return codex_approved_tools_storage();
    }

    namespace
    {
        [[nodiscard]] bool read_whole_file(const std::filesystem::path& path, std::string& out)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return false;
            }
            out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            return !in.bad();
        }
    } // namespace

    CodexRulesResult provision_codex_rules(
        const std::filesystem::path& project_dir, const std::filesystem::path& install_dir,
        const std::vector<std::filesystem::path>& dev_roots)
    {
        CodexRulesResult result;
        result.target = project_dir / ".codex" / "rules" / kCodexRulesFileName;

        std::vector<std::filesystem::path> candidates;
        if (!install_dir.empty())
        {
            candidates.push_back(install_dir / "codex" / "rules" / kCodexRulesFileName);
        }
        for (const auto& root : dev_roots)
        {
            if (!root.empty())
            {
                candidates.push_back(root / "packaging" / "codex" / "rules" / kCodexRulesFileName);
            }
        }
        std::string looked;
        for (const auto& candidate : candidates)
        {
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec) && !ec)
            {
                result.source = candidate;
                break;
            }
            looked += (looked.empty() ? "" : ", ") + candidate.generic_string();
        }
        if (result.source.empty())
        {
            result.status = CodexRulesStatus::source_missing;
            result.detail = looked.empty() ? "no package directory and no source tree to look in" : "looked in " + looked;
            return result;
        }

        std::string wanted;
        if (!read_whole_file(result.source, wanted))
        {
            result.status = CodexRulesStatus::failed;
            result.detail = "could not read " + result.source.generic_string();
            return result;
        }
        std::string current;
        std::error_code ec;
        if (std::filesystem::is_regular_file(result.target, ec) && !ec && read_whole_file(result.target, current) && current == wanted)
        {
            result.status = CodexRulesStatus::unchanged;
            return result;
        }
        std::filesystem::create_directories(result.target.parent_path(), ec);
        if (ec)
        {
            result.status = CodexRulesStatus::failed;
            result.detail = "could not create " + result.target.parent_path().generic_string() + ": " + ec.message();
            return result;
        }
        {
            std::ofstream out(result.target, std::ios::binary | std::ios::trunc);
            if (!out || !out.write(wanted.data(), static_cast<std::streamsize>(wanted.size())))
            {
                result.status = CodexRulesStatus::failed;
                result.detail = "could not write " + result.target.generic_string();
                return result;
            }
        }
        result.status = CodexRulesStatus::written;
        return result;
    }

    CodexRulesResult provision_codex_rules(
        const std::filesystem::path& project_dir, const std::vector<std::filesystem::path>& dev_roots)
    {
        return provision_codex_rules(project_dir, Platform::self_exe().parent_path(), dev_roots);
    }

    std::string describe_codex_rules(const CodexRulesResult& result)
    {
        const std::string prefix = "Codex guard rules: " + result.target.generic_string() + " ";
        switch (result.status)
        {
        case CodexRulesStatus::written:
            return prefix + "written";
        case CodexRulesStatus::unchanged:
            return prefix + "unchanged";
        case CodexRulesStatus::source_missing:
            return prefix + "source missing (" + result.detail
                + "); this Codex session runs without the git guard rules. The release package ships them as codex/rules/"
                + kCodexRulesFileName;
        case CodexRulesStatus::failed:
            break;
        }
        return prefix + "not written (" + result.detail + "); this Codex session runs without the git guard rules";
    }

    std::expected<void, std::string> write_codex_config_stdio(
        const std::string& config_path, const std::string& project_root, const std::string& command,
        const std::string& repo_root)
    {
        return write_codex_config_stdio(config_path, project_root, command, repo_root, codex_approved_tool_names());
    }

    std::expected<void, std::string> write_codex_config_stdio(
        const std::string& config_path, const std::string& project_root, const std::string& command,
        const std::string& repo_root, const std::vector<std::string>& approved_tools)
    {
        std::string original;
        if (std::filesystem::exists(config_path))
        {
            std::ifstream in(config_path, std::ios::binary);
            if (!in) return std::unexpected("could not read " + config_path);
            original.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            if (!in.eof() && in.fail()) return std::unexpected("could not read " + config_path);
        }

        // Keep unrelated TOML text exactly as found. Kaarne-owned KEYS are
        // regenerated (so a copied primary-checkout config cannot retain its
        // primary root in a managed worktree); every other key or table under
        // mcp_servers.<key>.* is carried over (owner-added settings survive).
        static const std::vector<std::string_view> kOwnedServerKeys = {
            "command", "cwd", "startup_timeout_sec", "tool_timeout_sec", "env_vars"};
        static const std::vector<std::string_view> kOwnedEnvKeys = {"KAARNE_PROJECT_ROOT", "KAARNE_REPO_ROOT"};
        const std::string server_table = "mcp_servers." + std::string(Brand::kMcpConfigKey);
        const std::string env_table = server_table + ".env";
        const std::string tools_prefix = server_table + ".tools.";
        std::vector<std::string> sorted_tools = approved_tools;
        std::sort(sorted_tools.begin(), sorted_tools.end());
        sorted_tools.erase(std::unique(sorted_tools.begin(), sorted_tools.end()), sorted_tools.end());
        std::vector<std::string> approved_table_names;
        for (const auto& tool : sorted_tools) approved_table_names.push_back(tools_prefix + toml_key_text(tool));

        std::string retained;
        std::vector<KaarneTable> kaarne_tables;
        std::ptrdiff_t current = -1; // index into kaarne_tables, -1 = outside any Kaarne table
        int depth = 0;               // open brackets of a multi-line value in progress
        bool skipping_owned_value = false;
        for (std::size_t start = 0; start < original.size();)
        {
            const auto end = original.find('\n', start);
            const auto next = end == std::string::npos ? original.size() : end + 1;
            std::string line(original.data() + start, next - start);
            start = next;
            if (!line.empty() && line.back() != '\n') line += '\n';

            if (depth > 0)
            {
                depth += bracket_delta(line);
                if (depth < 0) depth = 0;
                if (!skipping_owned_value)
                {
                    if (current >= 0) kaarne_tables[static_cast<std::size_t>(current)].lines.push_back(line);
                    else retained += line;
                }
                if (depth == 0) skipping_owned_value = false;
                continue;
            }

            const auto trimmed = trim_view(line);
            if (trimmed.starts_with('['))
            {
                const auto close = trimmed.find(']');
                if (close == std::string_view::npos)
                    return std::unexpected(config_path + " contains a malformed TOML table header");
                std::string table(trim_view(trimmed.substr(1, close - 1)));
                if (table == server_table || table.starts_with(server_table + "."))
                {
                    auto it = std::find_if(
                        kaarne_tables.begin(), kaarne_tables.end(), [&](const KaarneTable& t) { return t.name == table; });
                    if (it == kaarne_tables.end())
                    {
                        kaarne_tables.push_back(KaarneTable{table, {}});
                        it = kaarne_tables.end() - 1;
                    }
                    current = it - kaarne_tables.begin();
                    continue;
                }
                current = -1;
                retained += line;
                continue;
            }

            if (current < 0)
            {
                depth = bracket_delta(line);
                if (depth < 0) depth = 0;
                retained += line;
                continue;
            }

            // Inside a Kaarne table: drop owned keys, keep everything else.
            auto& table = kaarne_tables[static_cast<std::size_t>(current)];
            const auto key = toml_key_of(trimmed);
            bool owned = false;
            if (!key.empty())
            {
                if (table.name == server_table)
                    owned = std::find(kOwnedServerKeys.begin(), kOwnedServerKeys.end(), key) != kOwnedServerKeys.end();
                else if (table.name == env_table)
                    owned = std::find(kOwnedEnvKeys.begin(), kOwnedEnvKeys.end(), key) != kOwnedEnvKeys.end();
                else if (key == "approval_mode")
                    owned = std::find(approved_table_names.begin(), approved_table_names.end(), table.name) !=
                            approved_table_names.end(); // a table for a tool we do not approve keeps its own value
            }
            depth = bracket_delta(line);
            if (depth < 0) depth = 0;
            skipping_owned_value = owned && depth > 0;
            if (!owned) table.lines.push_back(line);
        }

        const auto quote = [](std::string_view value) {
            std::string out = "\"";
            for (char ch : value)
            {
                if (ch == '\\' || ch == '"') out += '\\';
                if (ch == '\n') { out += "\\n"; continue; }
                if (ch == '\r') { out += "\\r"; continue; }
                out += ch;
            }
            out += '"';
            return out;
        };
        // The unowned body of a Kaarne table, edge blank lines trimmed so a
        // second run reproduces the first byte for byte.
        const auto extras_of = [&](const std::string& name) {
            std::string text;
            for (const auto& t : kaarne_tables)
            {
                if (t.name != name) continue;
                for (const auto& l : t.lines) text += l;
            }
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t'))
                text.pop_back();
            std::size_t lead = 0;
            while (lead < text.size() && (text[lead] == '\n' || text[lead] == '\r')) ++lead;
            text.erase(0, lead);
            if (!text.empty()) text += '\n';
            return text;
        };

        while (!retained.empty() && (retained.back() == '\n' || retained.back() == '\r')) retained.pop_back();
        if (!retained.empty()) retained += "\n\n";
        retained += "[" + server_table + "]\ncommand = " + quote(command) + "\ncwd = " + quote(project_root) +
                    "\nstartup_timeout_sec = 60\ntool_timeout_sec = 1800\n"
                    // NAMES only: Codex forwards these from its own process env to the
                    // nested Kaarne, so a launched session keeps its identity. No value
                    // is read or written here.
                    "env_vars = [\"KAARNE_AGENT_SESSION_ID\", \"KAARNE_AGENT_ROLE\", \"KAARNE_DAEMON_URL\", \"KAARNE_DAEMON_TOKEN\"]\n";
        retained += extras_of(server_table);
        retained += "\n[" + env_table + "]\n";
        retained += "KAARNE_PROJECT_ROOT = " + quote(project_root) + "\n";
        if (!repo_root.empty()) retained += "KAARNE_REPO_ROOT = " + quote(repo_root) + "\n";
        retained += extras_of(env_table);

        // One approval table per registered tool (the form `session`
        // uses), then every other table the user added, in file order.
        std::vector<std::string> emitted = {server_table, env_table};
        for (const auto& tool : sorted_tools)
        {
            const std::string name = tools_prefix + toml_key_text(tool);
            retained += "\n[" + name + "]\napproval_mode = \"approve\"\n";
            retained += extras_of(name);
            emitted.push_back(name);
        }
        for (const auto& t : kaarne_tables)
        {
            if (std::find(emitted.begin(), emitted.end(), t.name) != emitted.end()) continue;
            retained += "\n[" + t.name + "]\n" + extras_of(t.name);
        }

        std::ofstream out(config_path, std::ios::binary | std::ios::trunc);
        if (!out) return std::unexpected("could not write " + config_path);
        out << retained;
        if (!out) return std::unexpected("could not write " + config_path);
        return {};
    }

    std::expected<void, std::string> write_daemon_sidecar(
        const std::string& worktree_path, const std::string& daemon_url, const std::string& daemon_token,
        const std::string& primary_checkout_root)
    {
        if (daemon_url.empty() && daemon_token.empty() && primary_checkout_root.empty())
        {
            return {}; // nothing to hand down — same convention as write_mcp_json_stdio's own env writes
        }

        // The raw user profile
        // directory is never a legitimate launch working dir (the launch
        // paths resolve a no-workingDir launch to a quick-chat scratch dir),
        // and `<profile>/.kaarne/daemon.json` is the file ONLY the daemon's
        // own boot refresh (write_home_daemon_sidecar) may author. Declined
        // silently here so a stray raw-profile working_dir reaching one of
        // the per-launch write sites can never plant a foreign
        // url/token there.
        if (daemon_sidecar_dir_is_raw_profile(std::filesystem::path(worktree_path)))
        {
            return {};
        }

        // test-only write-side guard:
        // counts (never blocks) a target outside temp/KAARNE_TEST_ROOT/KAARNE_HOME.
        note_daemon_sidecar_write_target(std::filesystem::path(worktree_path));

        return write_daemon_sidecar_file(
            brand_dir_under(std::filesystem::path(worktree_path)), daemon_url, daemon_token, primary_checkout_root, /*merge_existing=*/true);
    }

    std::expected<void, std::string> write_home_daemon_sidecar(
        const std::filesystem::path& home_dir, const std::string& daemon_url, const std::string& daemon_token)
    {
        if (home_dir.empty() || daemon_url.empty() || daemon_token.empty())
        {
            return {};
        }
        note_daemon_sidecar_write_target(home_dir);
        return write_daemon_sidecar_file(home_dir, daemon_url, daemon_token, "", /*merge_existing=*/false);
    }

    DaemonSidecarCoords read_daemon_sidecar(const std::string& dir)
    {
        DaemonSidecarCoords result;
        if (dir.empty())
        {
            return result;
        }

        const std::filesystem::path sidecar_path = brand_file_for_read(std::filesystem::path(dir), "daemon.json");
        // Counted BEFORE the existence check -- this is "an attempt was
        // made to consult this candidate," not "a file was successfully
        // opened," matching daemon_sidecar_read_attempts_for_tests()'s own
        // "whether or not the file actually exists" contract.
        g_daemon_sidecar_read_attempts.fetch_add(1, std::memory_order_relaxed);

        std::error_code exists_ec;
        if (!std::filesystem::exists(sidecar_path, exists_ec) || exists_ec)
        {
            return result;
        }
        std::ifstream in(sidecar_path, std::ios::binary);
        if (!in)
        {
            return result;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        const auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            return result;
        }
        if (const auto it = parsed.find("daemon_url"); it != parsed.end() && it->is_string() && !it->get<std::string>().empty())
        {
            result.daemon_url = it->get<std::string>();
        }
        if (const auto it = parsed.find("daemon_token"); it != parsed.end() && it->is_string() && !it->get<std::string>().empty())
        {
            result.daemon_token = it->get<std::string>();
        }
        if (const auto it = parsed.find("primary_checkout_root"); it != parsed.end() && it->is_string() && !it->get<std::string>().empty())
        {
            result.primary_checkout_root = it->get<std::string>();
        }
        return result;
    }

    std::size_t daemon_sidecar_read_attempts_for_tests()
    {
        return g_daemon_sidecar_read_attempts.load(std::memory_order_relaxed);
    }

    namespace
    {
        // State behind the write-side guard seam declared in the header.
        std::atomic<std::size_t> g_daemon_sidecar_outside_writes{0};
        std::mutex g_daemon_sidecar_outside_mutex;
        std::string g_daemon_sidecar_last_outside_write;
        std::vector<std::filesystem::path> g_daemon_sidecar_extra_roots;

        // Resolved, forward-slashed, trailing-slash-free comparison key
        // (lowercased on Windows, where the filesystem is case-insensitive
        // and a temp path can come back with a different drive-letter case
        // from one API to the next).
        [[nodiscard]] std::string sidecar_path_key(const std::filesystem::path& p)
        {
            std::error_code ec;
            std::filesystem::path resolved = std::filesystem::weakly_canonical(p, ec);
            if (ec)
            {
                resolved = p.lexically_normal();
            }
            std::string key = resolved.generic_string();
            while (key.size() > 1 && key.back() == '/')
            {
                key.pop_back();
            }
            return Platform::path_key(std::move(key));
        }
    } // namespace

    bool daemon_sidecar_dir_is_test_scoped(const std::filesystem::path& dir, const std::vector<std::filesystem::path>& allowed_roots)
    {
        if (dir.empty())
        {
            return false;
        }
        const std::string dir_key = sidecar_path_key(dir);
        for (const auto& root : allowed_roots)
        {
            if (root.empty())
            {
                continue;
            }
            const std::string root_key = sidecar_path_key(root);
            if (root_key.empty() || root_key == "/")
            {
                continue; // a filesystem root scopes nothing
            }
            if (dir_key == root_key || (dir_key.size() > root_key.size() && dir_key.compare(0, root_key.size(), root_key) == 0 &&
                                        dir_key[root_key.size()] == '/'))
            {
                return true;
            }
        }
        return false;
    }

    void note_daemon_sidecar_write_target(const std::filesystem::path& dir)
    {
        std::vector<std::filesystem::path> roots;
        std::error_code ec;
        const std::filesystem::path temp_root = std::filesystem::temp_directory_path(ec);
        if (!ec)
        {
            roots.push_back(temp_root);
        }
        if (const auto test_root = brand_env("TEST_ROOT"); test_root && !test_root->empty())
        {
            roots.emplace_back(*test_root);
        }
        if (const auto home = brand_env("HOME"); home && !home->empty())
        {
            roots.emplace_back(*home);
        }
        {
            std::lock_guard<std::mutex> lock(g_daemon_sidecar_outside_mutex);
            roots.insert(roots.end(), g_daemon_sidecar_extra_roots.begin(), g_daemon_sidecar_extra_roots.end());
        }
        if (daemon_sidecar_dir_is_test_scoped(dir, roots))
        {
            return;
        }
        std::lock_guard<std::mutex> lock(g_daemon_sidecar_outside_mutex);
        g_daemon_sidecar_last_outside_write = dir.string();
        g_daemon_sidecar_outside_writes.fetch_add(1, std::memory_order_relaxed);
    }

    bool daemon_sidecar_dir_is_raw_profile(const std::filesystem::path& dir)
    {
        if (dir.empty())
        {
            return false;
        }
        const std::string dir_key = sidecar_path_key(dir);
        for (const char* var : {"USERPROFILE", "HOME"})
        {
            const auto profile = getenv_string(var);
            if (profile && !profile->empty() && sidecar_path_key(std::filesystem::path(*profile)) == dir_key)
            {
                return true;
            }
        }
        return false;
    }

    std::size_t daemon_sidecar_writes_outside_test_roots_for_tests()
    {
        return g_daemon_sidecar_outside_writes.load(std::memory_order_relaxed);
    }

    std::string daemon_sidecar_last_outside_write_for_tests()
    {
        std::lock_guard<std::mutex> lock(g_daemon_sidecar_outside_mutex);
        return g_daemon_sidecar_last_outside_write;
    }

    void add_daemon_sidecar_test_scoped_root_for_tests(const std::filesystem::path& root)
    {
        std::lock_guard<std::mutex> lock(g_daemon_sidecar_outside_mutex);
        g_daemon_sidecar_extra_roots.push_back(root);
    }

    void reset_daemon_sidecar_outside_writes_for_tests()
    {
        std::lock_guard<std::mutex> lock(g_daemon_sidecar_outside_mutex);
        g_daemon_sidecar_outside_writes.store(0, std::memory_order_relaxed);
        g_daemon_sidecar_last_outside_write.clear();
    }

    std::expected<void, std::string> write_mcp_json_http(
        const std::string& mcp_json_path, const std::string& server_url, const std::string& token_env_var)
    {
        auto loaded = load_mcp_json(mcp_json_path);
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        auto& config = *loaded;
        auto& servers = config.at("mcpServers");
        auto& kaarne_entry = kaarne_server_entry(servers,
            nlohmann::json{{"type", "http"}, {"url", server_url + "/mcp"},
                {"headers", nlohmann::json{{"Authorization", "Bearer ${" + token_env_var + "}"}}}});
        kaarne_entry["url"] = server_url + "/mcp";
        if (!kaarne_entry.contains("headers") || !kaarne_entry.at("headers").is_object())
        {
            kaarne_entry["headers"] = nlohmann::json::object();
        }
        kaarne_entry.at("headers")["Authorization"] = "Bearer ${" + token_env_var + "}";

        return write_mcp_json(mcp_json_path, config);
    }
} // namespace kaarne
