// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PathNormalize.hpp"

#include <filesystem>

namespace kaarne::Storage
{
    // Normalizes a path's own spelling before it ever reaches storage —
    // deliberately lexical only, never filesystem-resolving. Without this,
    // the same physical file indexed once as "C:\Projects\app\..." and again
    // as "c:\projects\app\..." (a different terminal, a different cwd, an IDE
    // that spells the drive letter differently) becomes two permanently
    // unrelated `file`/`symbol` rows: symbol_id bakes the path text
    // directly into its hash (see IndexFile.cpp's index_file), so two
    // spellings of one file fork its history forever and orphan any edge
    // whose endpoint lands on whichever spelling a later query didn't use
    // (root cause of `graph`'s calls walk silently
    // returning nothing for a symbol with real, known callers).
    //
    // lexically_normal (not weakly_canonical) is the deliberate choice:
    // `path` here is NOT always an absolute local filesystem path — the
    // remote/HTTP ingest channel (kaarne-index CLI, RemoteIngestJob) passes
    // repo-relative paths like "a.cpp" or "src/widget.cpp" that were never
    // resolved against and often don't exist on THIS machine at all (the
    // server only ever sees blob content by hash, not the client's
    // filesystem). An earlier version of this function called
    // weakly_canonical, which resolves a relative path against this
    // process's own current_path() — silently turning "a.cpp" into an
    // absolute path rooted in wherever the server happened to be launched
    // from, and breaking every relative-path caller (caught by the test
    // suite: 20 failures, remote ingest and stdio round-trip tests alike).
    // lexically_normal only collapses "."/".."/redundant separators within
    // the string as given — it never touches the filesystem or anchors a
    // relative path to anything, so "a.cpp" stays "a.cpp" and only
    // genuinely absolute paths gain the casing/separator fix this exists
    // for.
    //
    // generic_string (forward slashes), not make_preferred's native-
    // separator string, matches the convention this codebase already uses
    // for path comparison — resolve_and_insert_includes (IndexFile.cpp)
    // builds its own lookup keys via generic_string() — and is what the
    // remote/HTTP ingest wire format sends ("src/nested/gadget.cpp"), so
    // backslash-converting here would have corrupted every repo-relative
    // path from that channel (forcing
    // native separators broke the include-resolution lookup and two
    // API-route path assertions expecting forward slashes).
    //
    // Uppercasing the drive letter is a Windows-only concern that's a
    // no-op everywhere else (POSIX, a driveless relative path), so it's
    // applied unconditionally rather than gated on the build platform.
    //
    // Deliberately never applied to repo_root_path: despite the name,
    // that argument is frequently an opaque workspace/repo slug (e.g.
    // "kaarne/storage", "ws/blob-map-repo"), not a filesystem path at all —
    // running this same normalization on it flips its "/" to "\" on
    // Windows and corrupts the identifier (caught the same way: 20 test
    // failures on the first pass that normalized both arguments
    // uniformly).
    std::string normalize_path(std::string_view raw_path)
    {
        std::string result = std::filesystem::path(raw_path).lexically_normal().generic_string();
        if (result.size() >= 2 && result[1] == ':' && result[0] >= 'a' && result[0] <= 'z')
        {
            result[0] = static_cast<char>(result[0] - 'a' + 'A');
        }
        return result;
    }

    std::optional<std::string> repo_relative_path(std::string_view local_root, std::string_view path)
    {
        if (local_root.empty())
        {
            return std::nullopt;
        }
        std::string root = normalize_path(local_root);
        const std::string full = normalize_path(path);
        // normalize_path never leaves a trailing slash except for a bare
        // root ("D:/") — strip defensively so the "+ '/'" below can't
        // double up.
        while (!root.empty() && root.back() == '/')
        {
            root.pop_back();
        }
        if (root.empty() || full.size() <= root.size() + 1 || !full.starts_with(root) || full[root.size()] != '/')
        {
            return std::nullopt;
        }
        return full.substr(root.size() + 1);
    }
} // namespace kaarne::Storage
