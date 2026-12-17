// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

// The paste-a-link grammar.
// PURE: it classifies and normalises a string; it resolves nothing, opens no socket, reads no file. The pull task (S-2)
// consumes the result.
//
// Accepted forms (everything else is refused with a reason):
//   ollama-library  `qwen3.6:27b`, `qwen3`, `user/model:tag`       -> pull_ref = the text as given
//   hf-repo         `hf.co/<user>/<repo>[:<quant>]`                 -> pull_ref = the text as given
//                   `https://huggingface.co/<user>/<repo>[/]`       -> pull_ref = `hf.co/<user>/<repo>`
//   hf-file         `https://huggingface.co/<user>/<repo>/resolve/main/<file>.gguf[?download=true]`
//                                                                    -> pull_ref = `hf.co/<user>/<repo>:<quant>`; the quant
//                   is derived from the file name (a name with no recognisable quant is refused)
//   url             `https://<host>/<path>/<file>.gguf[?download=true]` (any other host) -> pull_ref = the URL,
//                   direct_url = true. Ruling Q-M-2: Ollama is the only downloader in v1, so the grammar ACCEPTS a
//                   direct .gguf URL but flags it; the pull task refuses it with the reason.
// Only https URLs are accepted (a plain http link is refused), no user-info, no fragment, no `..` segment, no query
// other than `download=true`, no whitespace or control characters, at most 512 bytes.
namespace kaarne::ModelHost
{
    enum class LinkKind
    {
        ollama_library,
        hf_repo,
        hf_file,
        url,
    };

    [[nodiscard]] const char* to_string(LinkKind kind);

    struct ParsedLink
    {
        LinkKind kind = LinkKind::ollama_library;
        std::string pull_ref;              // what `ollama pull` is given (or the URL for kind url)
        std::string name;                  // the short display name: library name:tag, HF repo, or the file stem
        std::optional<std::string> quant;  // `Q4_K_M`, from the `:<quant>` suffix or the file name
        std::optional<std::string> file;   // hf-file / url: the .gguf file name
        bool direct_url = false;           // kind url: Ollama cannot pull it (Q-M-2); S-2 refuses it
    };

    // The quant token in a GGUF file name ("Qwen3-30B-A3B-Q4_K_M.gguf" -> "Q4_K_M"), upper-cased; nullopt when none.
    [[nodiscard]] std::optional<std::string> quant_from_file_name(std::string_view file_name);

    [[nodiscard]] std::expected<ParsedLink, std::string> parse_store_link(std::string_view link);
} // namespace kaarne::ModelHost
