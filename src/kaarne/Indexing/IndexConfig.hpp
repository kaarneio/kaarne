// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The per-repo index
// configuration file, the HARD dotfile rule and the secrets denylist — the
// three filters every path passes before it can reach the index.
//
// 1. `<local_root>/.kaarne/index.json` (precedent: `.kaarne/build.json`,
//    BuildProfileDetector.cpp's apply_build_json_override):
//      {"version":1, "exclude":["<glob>",...], "excludeExtensions":[".uid",".import"],
//       "nested":{"<rel path>": "exclude|partial|full|link" | {"mode":"link","repo":"ws/key"}},
//       "nestedDefault":"exclude", "maxDepth":null, "depth":"declarations" (optional; absent = full),
//       "writtenBy":"kaarne <version>", "writtenAt":"<iso>"}
//    Read at the start of every directory index run and dry run (no DB
//    column, no cache). Precedence per field: explicit tool argument >
//    index.json > built-in default (the Godot preset: excludeExtensions
//    defaults to .uid/.import when a `project.godot` exists under the root).
//    `nested`/`nestedDefault` choose what happens to nested git boundaries
//    (NestedConfig below; the planner acts on them). A missing file is silent; an unreadable/invalid one is the
//    `index_config_invalid` warning, never a failed run. Written ONCE, by the
//    first real (non-dry-run) directory index of a repo that has no recorded
//    local_root, and never over an existing file (it is the user's file).
//
// 2. The HARD dotfile rule: a path with ANY dot-prefixed component (relative
//    to the repo/walk root) is never indexed — tracked or not, walked or
//    included, by every entry point. `.` and `..` are navigation, not names.
//
// 3. The secrets denylist (is_denied_secret_path): wins over every include,
//    the index.json file and git's tracked status. Not configurable in v1 —
//    an `allowSecrets` knob is exactly the blanket bypass to avoid.
//
// 4. The REAL path (closes a junction bypass): the
//    rules above are also judged on the file's real location — every
//    directory junction, symlink and 8.3 short name resolved
//    (classify_real_path_for_index, weakly_canonical on both the file and the
//    root). A path whose real location has a dot component, matches the
//    denylist, or leaves the root (an absolute `include` elsewhere, a
//    junction/symlink pointing out of the repo) is refused, whatever its
//    caller-given spelling looks like. A junction/symlink to an ordinary
//    in-root, non-dot location stays accepted.
//
//    KNOWN LIMIT — hardlinks: a hardlink is a second, equally real NAME for
//    the same bytes (like a copy); name- and location-based rules cannot see
//    that `notes.txt` and `.env` share content. Not solved here by design.
//
// GLOB SEMANTICS (exclude): patterns match forward-slash, repo-relative
// paths, case-sensitively. `*` matches any run of characters except '/',
// `?` exactly one character except '/', `**` any run including '/' (and
// `**/` also matches zero directories, so "**/x.gd" matches "x.gd"). A
// pattern with no '/' matches the file NAME in any directory ("*.tmp"); a
// pattern with a '/' matches the whole relative path ("addons/**"); a
// trailing '/' means everything below that directory ("addons/" ==
// "addons/**"). A leading "/" or "./" anchors to the root and is dropped.

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Indexing
{
    // How much of a sniffable file (config.json, ...) the denylist reads.
    inline constexpr std::size_t kSecretSniffBytes = 64 * 1024;

    // The dot rule. `relative_path` uses '/' or '\' separators.
    [[nodiscard]] bool has_hidden_component(std::string_view relative_path);

    // See the header comment for the semantics.
    [[nodiscard]] bool glob_match(std::string_view pattern, std::string_view relative_path);

    // Name patterns only (case-insensitive, any directory): .env, .env.*,
    // *.pem, *.key, *.p12, *.pfx, *.jks, *.kdbx, id_rsa*, id_ed25519*,
    // id_ecdsa*, *.ppk, .netrc, .npmrc, .pypirc, .htpasswd, daemon.json,
    // credentials*, secrets.*, *.secret, *.secrets, *.token.
    [[nodiscard]] bool is_denied_secret_name(std::string_view relative_path);

    // config.json, settings.json, *.local.json (case-insensitive): denied
    // only when their first kSecretSniffBytes carry a token-shaped key.
    [[nodiscard]] bool is_secret_sniff_candidate(std::string_view relative_path);

    // A token-shaped key in the first kSecretSniffBytes of `content`:
    // "token", "api_key", "apiKey", "secret", "password" (as quoted JSON
    // keys, case-insensitive) or "Authorization: Bearer".
    [[nodiscard]] bool has_token_shaped_key(std::string_view content);

    // THE denylist decision for a file on disk: a denied name, or a sniff
    // candidate whose first kSecretSniffBytes of `on_disk` carry a
    // token-shaped key. A sniff candidate that cannot be read is denied
    // (fail closed). `on_disk` empty: name patterns only.
    [[nodiscard]] bool is_denied_secret_path(std::string_view relative_path, const std::filesystem::path& on_disk = {});

    // The same decision when the content is already in hand (action="file",
    // remote ingest, the directory job's own read).
    [[nodiscard]] bool is_denied_secret_content(std::string_view relative_path, std::string_view content);

    enum class IndexRefusal
    {
        None,
        Dotfile,
        Secret,
        OutsideRoot, // the real (resolved) location leaves the root, or could not be resolved (fail closed)
    };

    // Dot rule first, then the denylist. The two entry points every caller
    // uses: by file on disk, or by content in hand.
    [[nodiscard]] IndexRefusal classify_path_for_index(std::string_view relative_path, const std::filesystem::path& on_disk = {});
    [[nodiscard]] IndexRefusal classify_content_for_index(std::string_view relative_path, std::string_view content);

    // The root the REAL-path rules compare against: weakly_canonical(root)
    // (junctions, symlinks and 8.3 names resolved). Empty when it cannot be
    // resolved — classify_real_path_for_index then refuses everything.
    // Compute once per run, not per file.
    [[nodiscard]] std::filesystem::path canonical_rules_root(const std::filesystem::path& root);

    // The rules on the file's REAL location: weakly_canonical(on_disk) made
    // relative to `canonical_root` (from canonical_rules_root). OutsideRoot
    // when that relative path is empty, starts with "..", the root/file
    // cannot be resolved, or the two are on different drives; otherwise
    // classify_path_for_index(real relative path, on_disk). `real_relative`
    // (optional) receives the forward-slash real relative path when inside.
    // Callers ALSO judge their own (lexical) spelling — a refusal by either
    // refuses the file.
    [[nodiscard]] IndexRefusal classify_real_path_for_index(const std::filesystem::path& on_disk, const std::filesystem::path& canonical_root,
                                                            std::string* real_relative = nullptr);

    // ---- index.json --------------------------------------------------------

    inline constexpr int kIndexConfigVersion = 1;

    // `<root>/.kaarne/index.json`.
    [[nodiscard]] std::filesystem::path index_config_path(const std::filesystem::path& root);

    struct IndexConfigFile
    {
        std::filesystem::path path;
        std::string status = "missing"; // "missing" | "loaded" | "invalid"
        std::string error;              // the parse/validation error(s) when status is "invalid" or a field was dropped
        // Each field: nullopt = absent from the file (or dropped as invalid).
        std::optional<std::vector<std::string>> exclude;
        std::optional<std::vector<std::string>> exclude_extensions;
        bool max_depth_present = false; // "maxDepth" key present (null = explicitly unbounded)
        std::optional<int> max_depth;
        std::string nested_json = "{}"; // preserved verbatim (serialized) for NestedConfig
        std::optional<std::string> nested_default;
        // "depth":"full"|"declarations" -- the index depth
        // of the WHOLE walked root. nullopt = absent or dropped as invalid.
        std::optional<std::string> depth;
        // Keys of `nested` refused by the dot rule (warning include_refused_dotfile).
        std::vector<std::string> refused_dot_entries;
        std::string written_by;
        std::string written_at;
    };

    // Reads and validates `<root>/.kaarne/index.json`. Never fails: a missing
    // file is status "missing"; an unreadable/unparseable/non-object file is
    // status "invalid" with `error`; an individually invalid field is
    // dropped and described in `error` (status stays "loaded").
    // `max_depth_ceiling`: a maxDepth above it (or negative) is dropped.
    [[nodiscard]] IndexConfigFile load_index_config(const std::filesystem::path& root, std::optional<int> max_depth_ceiling = std::nullopt);

    // ---- nested-repo modes ----------------------------
    //
    // One `nested` entry: the boundary path (relative to the repo root,
    // normalized: '/' separators, no leading "./", no trailing '/'), its mode
    // (exclude|partial|full|link) and, for link, the canonical "ws/key" of
    // the standalone repo that holds those files (empty when the entry named
    // none — the planner refuses such a link with nested_link_target_unknown).
    struct NestedModeEntry
    {
        std::string path;
        std::string mode;
        std::string link_repo;
        std::string source; // "argument" | "index.json"
    };

    // Parses the text of one `nested` JSON object (index.json's or the tool
    // argument's). An entry whose value is not a valid mode string or a
    // {"mode": ...} object is skipped and described in `errors`; a key with a
    // dot-prefixed component is skipped into `refused_dot` (the hard dotfile
    // rule); a non-object is one error. Never throws.
    [[nodiscard]] std::vector<NestedModeEntry> parse_nested_entries(
        std::string_view json_object_text, std::string_view source, std::string& errors, std::vector<std::string>& refused_dot);

    // The resolved nested-mode configuration of one run. Precedence:
    // explicit argument > index.json > built-in default — where the built-in
    // default is `exclude` for a first onboarding (no recorded local_root)
    // and `full` for an already-indexed repo (nothing changes silently).
    // A string `nested` argument is the mode for EVERY boundary (index.json's
    // per-path entries included); an object argument names paths, and every
    // other path falls back to index.json's entry, then its nestedDefault,
    // then the built-in default.
    struct NestedConfig
    {
        std::string default_mode = "exclude";
        std::string default_source = "default";
        bool argument_applies_to_all = false;
        std::vector<NestedModeEntry> entries; // argument entries first, then index.json's for other paths
        std::string argument_error;           // the invalid parts of the `nested` argument (a warning, never a failure)
        std::vector<std::string> argument_refused_dot;
    };

    struct ResolvedNestedMode
    {
        std::string mode;
        std::string link_repo;
        std::string source;      // "argument" | "index.json" | "default"
        bool from_entry = false; // a per-path entry matched (not the blanket argument or a default)
    };

    // The mode one boundary gets (`path` normalized like an entry key).
    [[nodiscard]] ResolvedNestedMode resolve_nested_mode(const NestedConfig& config, std::string_view path);

    // The explicit tool arguments (nullopt = not carried by the call).
    struct IndexConfigArgs
    {
        std::optional<std::vector<std::string>> exclude;
        std::optional<std::vector<std::string>> exclude_extensions;
        std::optional<int> max_depth;
        std::optional<int> max_depth_ceiling; // the index_max_depth setting, for validating index.json
        // The `nested` argument — a string (one mode for every boundary)
        // or anything else serialized (an object of per-path modes; a
        // non-object is reported invalid by resolve_nested_config).
        std::optional<std::string> nested_mode;
        std::optional<std::string> nested_json;
        // The `depth` argument ("full" | "declarations"),
        // already validated by the caller (is_valid_index_depth).
        std::optional<std::string> depth;
    };

    // "full" | "declarations".
    [[nodiscard]] bool is_valid_index_depth(std::string_view depth);

    // The resolved top-level depth of one run: argument > index.json > "full".
    struct IndexDepthChoice
    {
        std::string mode = "full";
        std::string source = "default"; // "argument" | "index.json" | "default"
    };
    [[nodiscard]] IndexDepthChoice resolve_index_depth(const IndexConfigArgs& args, const IndexConfigFile& file);

    [[nodiscard]] NestedConfig resolve_nested_config(const IndexConfigArgs& args, const IndexConfigFile& file, bool first_onboarding);

    // ---- per-file index depth from the nested modes ----
    //
    // Which stored paths are indexed declarations-only (a `partial` nested
    // boundary) and which are EXPLICITLY full. Both lists hold path PREFIXES
    // with a trailing '/', in the spelling the job's stored paths use:
    // repo-relative ("vendor/lib/") when `absolute_base` is empty, else
    // Storage::normalize_path(absolute_base / path) + "/" (the CLI's local
    // mode and direct-call tests store absolute paths). Longest prefix wins.
    //   declarations: boundaries whose resolved mode is `partial`.
    //   full:         boundaries whose resolved mode is `full` and was NAMED
    //                 (argument or index.json) -- the caller asked for it, so
    //                 files stored as declarations are upgraded. A `full`
    //                 that is only the built-in default for an already
    //                 indexed repo is NOT listed: stored-partial files stay
    //                 partial until someone says `full` (defence in depth).
    struct DepthPrefixes
    {
        std::vector<std::string> declarations;
        std::vector<std::string> full;
    };

    // One boundary path in the prefix spelling above (trailing '/').
    [[nodiscard]] std::string depth_prefix_for_path(const std::string& path, const std::filesystem::path& absolute_base = {});

    // The ONE helper every DirectoryIndexJob constructor goes through.
    // `boundary_paths` (the planner has them: every top-level nested
    // boundary, repo-relative) resolves each boundary individually, so a
    // `nestedDefault`/blanket `partial` is honoured. nullptr (auto-repair,
    // which does not discover) resolves only the entries the config names.
    [[nodiscard]] DepthPrefixes resolve_depth_prefixes(
        const NestedConfig& config, const std::vector<std::string>* boundary_paths, const std::filesystem::path& absolute_base = {});

    // Auto-repair's flavour: reads `<local_root>/.kaarne/index.json` (no
    // explicit arguments, an already-indexed repo) and resolves its named
    // entries. Empty when the file is missing/invalid or names none.
    [[nodiscard]] DepthPrefixes resolve_depth_prefixes_for_repo(
        const std::filesystem::path& local_root, std::optional<int> max_depth_ceiling = std::nullopt);

    // How a stored path is indexed given the prefixes: 1 = declarations,
    // 0 = full (an explicit `full` prefix matched), -1 = no prefix matched.
    // Longest matching prefix wins.
    [[nodiscard]] int depth_for_stored_path(std::string_view stored_path, const DepthPrefixes& prefixes);

    // The root-wide prefix of a top-level `depth`: the EMPTY
    // string, which every stored path starts with whatever its spelling
    // (repo-relative, or the CLI's relative or absolute no-local_root paths).
    // Longer (nested) prefixes still win, so an explicit nested `full`
    // boundary inside a declarations repo is upgraded and a nested `partial`
    // boundary inside an explicit full repo stays partial.
    [[nodiscard]] std::string root_depth_prefix();

    // Adds the root prefix a resolved top-level depth implies: "declarations"
    // -> a declarations prefix; an EXPLICIT (argument / index.json) "full" ->
    // a full prefix (files stored as declarations are upgraded, like an
    // explicitly named nested `full`); the built-in default adds nothing.
    void add_root_depth_prefix(DepthPrefixes& prefixes, const IndexDepthChoice& depth);

    // "argument" | "index.json" | "default" | "preset:godot"
    struct EffectiveIndexConfig
    {
        IndexConfigFile file;
        std::optional<std::string> preset; // "godot" when the preset was detected
        std::vector<std::string> exclude;
        std::string exclude_source = "default";
        std::vector<std::string> exclude_extensions;
        std::string exclude_extensions_source = "default";
        std::optional<int> max_depth; // nullopt: no configured cap (built-in onboarding default may still apply)
        std::string max_depth_source = "default";
        NestedConfig nested;
        std::string depth = "full"; // top-level index depth, "full" | "declarations"
        std::string depth_source = "default";
    };

    // Applies the precedence. `godot_detected`: a project.godot exists under the root.
    // `first_onboarding`: picks the built-in nested default (exclude
    // when true, full when false) — see NestedConfig.
    [[nodiscard]] EffectiveIndexConfig resolve_index_config(
        const IndexConfigArgs& args, IndexConfigFile file, bool godot_detected, bool first_onboarding = true);

    // The Godot preset's excludeExtensions.
    [[nodiscard]] const std::vector<std::string>& godot_preset_exclude_extensions();

    // True when the config's exclude/excludeExtensions drop `relative_path`.
    // Extensions compare case-insensitively against the file name's last
    // extension; a name with no '.' after its first character has none.
    [[nodiscard]] bool is_excluded_by_extension(const EffectiveIndexConfig& config, std::string_view relative_path);
    [[nodiscard]] bool is_excluded_by_glob(const EffectiveIndexConfig& config, std::string_view relative_path);

    // The file body written by the first real index: the effective
    // exclude/excludeExtensions, the explicit maxDepth (or null), the
    // effective nested entries and nestedDefault (what this run applied —
    // "exclude" unless the call said otherwise; always writing "exclude"
    // would make a first run with nested="full" write a file
    // that excluded — and on the next run deleted — the files it had just
    // indexed), writtenBy/writtenAt.
    [[nodiscard]] std::string render_index_config(const EffectiveIndexConfig& config, const std::optional<int>& explicit_max_depth,
                                                  std::string_view written_by, std::string_view written_at);

    // Writes `<root>/.kaarne/index.json` with `body` only when the file does
    // not exist (creates `.kaarne/` as needed). Returns true when THIS call
    // wrote it, false when a file was already there; an error string when
    // the write failed (the caller reports it as a warning, never a failure).
    [[nodiscard]] std::expected<bool, std::string> write_index_config_if_absent(const std::filesystem::path& root, std::string_view body);
} // namespace kaarne::Indexing
