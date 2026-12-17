// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/StoreLink.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace kaarne::ModelHost
{
    namespace
    {
        constexpr std::size_t kMaxLinkBytes = 512;

        [[nodiscard]] bool is_alnum(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool is_digit(char c)
        {
            return std::isdigit(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] std::string upper(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return out;
        }

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] bool starts_with(std::string_view text, std::string_view prefix)
        {
            return text.substr(0, prefix.size()) == prefix;
        }

        [[nodiscard]] bool ends_with_ci(std::string_view text, std::string_view suffix)
        {
            return text.size() >= suffix.size() && lower(text.substr(text.size() - suffix.size())) == lower(suffix);
        }

        // A name segment: [A-Za-z0-9] first, then [A-Za-z0-9._-]; no "..".
        [[nodiscard]] bool is_name_segment(std::string_view text)
        {
            if (text.empty() || !is_alnum(text.front()) || text.find("..") != std::string_view::npos)
            {
                return false;
            }
            return std::all_of(text.begin(), text.end(), [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-'; });
        }

        [[nodiscard]] std::vector<std::string_view> split(std::string_view text, char separator)
        {
            std::vector<std::string_view> parts;
            std::size_t start = 0;
            while (true)
            {
                const std::size_t cut = text.find(separator, start);
                if (cut == std::string_view::npos)
                {
                    parts.push_back(text.substr(start));
                    break;
                }
                parts.push_back(text.substr(start, cut - start));
                start = cut + 1;
            }
            return parts;
        }

        [[nodiscard]] std::string_view strip_gguf(std::string_view file_name)
        {
            return file_name.substr(0, file_name.size() - 5);
        }

        [[nodiscard]] std::unexpected<std::string> refuse(std::string reason)
        {
            return std::unexpected(std::move(reason));
        }

        // hf.co/<user>/<repo>[:<quant>]
        [[nodiscard]] std::expected<ParsedLink, std::string> parse_hf_reference(std::string_view link)
        {
            const std::string_view rest = link.substr(std::string_view("hf.co/").size());
            std::string_view repo_part = rest;
            std::optional<std::string> quant;
            if (const std::size_t colon = rest.find(':'); colon != std::string_view::npos)
            {
                repo_part = rest.substr(0, colon);
                const std::string_view quant_text = rest.substr(colon + 1);
                if (!is_name_segment(quant_text))
                {
                    return refuse("the quant after ':' in \"" + std::string(link) + "\" must be letters, digits, '.', '_' or '-' (for example hf.co/user/repo:Q4_K_M)");
                }
                quant = std::string(quant_text);
            }
            const auto parts = split(repo_part, '/');
            if (parts.size() != 2 || !is_name_segment(parts[0]) || !is_name_segment(parts[1]))
            {
                return refuse("\"" + std::string(link) + "\" is not hf.co/<user>/<repo>[:<quant>]");
            }
            ParsedLink parsed;
            parsed.kind = LinkKind::hf_repo;
            parsed.pull_ref = std::string(link);
            parsed.name = std::string(parts[1]);
            parsed.quant = std::move(quant);
            return parsed;
        }

        [[nodiscard]] bool is_host(std::string_view host)
        {
            if (host.empty() || !is_alnum(host.front()))
            {
                return false;
            }
            return std::all_of(host.begin(), host.end(), [](char c) { return is_alnum(c) || c == '.' || c == '-'; });
        }

        [[nodiscard]] bool is_path_segment(std::string_view segment)
        {
            if (segment.empty() || segment == "." || segment == "..")
            {
                return false;
            }
            return std::all_of(segment.begin(), segment.end(),
                [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-' || c == '~' || c == '%' || c == '+'; });
        }

        [[nodiscard]] std::expected<ParsedLink, std::string> parse_url(std::string_view link)
        {
            if (starts_with(link, "http://"))
            {
                return refuse("plain http links are refused; use https");
            }
            if (!starts_with(link, "https://"))
            {
                return refuse("only https links are accepted");
            }
            std::string_view rest = link.substr(std::string_view("https://").size());
            if (rest.find('@') != std::string_view::npos)
            {
                return refuse("a link with user-info (user@host) is refused");
            }
            if (rest.find('#') != std::string_view::npos)
            {
                return refuse("a link with a #fragment is refused");
            }
            if (const std::size_t query = rest.find('?'); query != std::string_view::npos)
            {
                if (rest.substr(query + 1) != "download=true")
                {
                    return refuse("the only query string accepted is ?download=true");
                }
                rest = rest.substr(0, query);
            }
            const std::size_t slash = rest.find('/');
            if (slash == std::string_view::npos)
            {
                return refuse("the link has no path");
            }
            const std::string_view host = rest.substr(0, slash);
            if (!is_host(host))
            {
                return refuse("\"" + std::string(host) + "\" is not a valid host name");
            }
            std::string_view path = rest.substr(slash + 1);
            if (path.empty())
            {
                return refuse("the link has no path");
            }
            const bool trailing_slash = !path.empty() && path.back() == '/';
            if (trailing_slash)
            {
                path.remove_suffix(1);
            }
            const auto segments = split(path, '/');
            for (const auto segment : segments)
            {
                if (!is_path_segment(segment))
                {
                    return refuse("the link path has an empty, '.', '..' or invalid segment");
                }
            }

            if (lower(host) == "huggingface.co")
            {
                if (segments.size() == 2)
                {
                    if (!is_name_segment(segments[0]) || !is_name_segment(segments[1]))
                    {
                        return refuse("the Hugging Face user/repo names are invalid");
                    }
                    ParsedLink parsed;
                    parsed.kind = LinkKind::hf_repo;
                    parsed.pull_ref = "hf.co/" + std::string(segments[0]) + "/" + std::string(segments[1]);
                    parsed.name = std::string(segments[1]);
                    return parsed;
                }
                if (segments.size() >= 5 && segments[2] == "resolve" && segments[3] == "main")
                {
                    if (!is_name_segment(segments[0]) || !is_name_segment(segments[1]))
                    {
                        return refuse("the Hugging Face user/repo names are invalid");
                    }
                    const std::string_view file_name = segments.back();
                    if (!ends_with_ci(file_name, ".gguf"))
                    {
                        return refuse("a Hugging Face file link must name a .gguf file");
                    }
                    std::optional<std::string> quant = quant_from_file_name(file_name);
                    if (!quant && segments.size() >= 6)
                    {
                        quant = quant_from_file_name(std::string(segments[segments.size() - 2]) + ".gguf"); // unsloth-style Q4_K_M/ folder
                    }
                    if (!quant)
                    {
                        return refuse("cannot tell the quant from the file name \"" + std::string(file_name) +
                                      "\"; use hf.co/" + std::string(segments[0]) + "/" + std::string(segments[1]) + ":<quant>");
                    }
                    ParsedLink parsed;
                    parsed.kind = LinkKind::hf_file;
                    parsed.pull_ref = "hf.co/" + std::string(segments[0]) + "/" + std::string(segments[1]) + ":" + *quant;
                    parsed.name = std::string(segments[1]);
                    parsed.quant = std::move(quant);
                    std::string file;
                    for (std::size_t i = 4; i < segments.size(); ++i)
                    {
                        file += (i == 4 ? "" : "/") + std::string(segments[i]);
                    }
                    parsed.file = std::move(file);
                    return parsed;
                }
                return refuse("a huggingface.co link must be /<user>/<repo> or /<user>/<repo>/resolve/main/<file>.gguf");
            }

            if (trailing_slash || !ends_with_ci(segments.back(), ".gguf"))
            {
                return refuse("a direct link must end in a .gguf file name");
            }
            ParsedLink parsed;
            parsed.kind = LinkKind::url;
            parsed.pull_ref = std::string(link);
            parsed.name = std::string(strip_gguf(segments.back()));
            parsed.file = std::string(segments.back());
            parsed.quant = quant_from_file_name(segments.back());
            parsed.direct_url = true;
            return parsed;
        }
    } // namespace

    const char* to_string(LinkKind kind)
    {
        switch (kind)
        {
        case LinkKind::ollama_library:
            return "ollama-library";
        case LinkKind::hf_repo:
            return "hf-repo";
        case LinkKind::hf_file:
            return "hf-file";
        case LinkKind::url:
            return "url";
        }
        return "ollama-library";
    }

    std::optional<std::string> quant_from_file_name(std::string_view file_name)
    {
        std::string stem = upper(file_name);
        if (stem.size() > 5 && stem.compare(stem.size() - 5, 5, ".GGUF") == 0)
        {
            stem.resize(stem.size() - 5);
        }
        std::optional<std::string> last;
        for (std::size_t i = 0; i < stem.size(); ++i)
        {
            if (i > 0 && is_alnum(stem[i - 1]))
            {
                continue; // a quant token starts at a boundary ('_' counts as one)
            }
            std::size_t end = i;
            if (stem.compare(i, 2, "IQ") == 0 || stem[i] == 'Q')
            {
                end = i + (stem[i] == 'Q' ? 1 : 2);
                if (end < stem.size() && is_digit(stem[end]))
                {
                    while (end < stem.size() && is_digit(stem[end]))
                    {
                        ++end;
                    }
                    while (end + 1 < stem.size() && stem[end] == '_' && is_alnum(stem[end + 1]))
                    {
                        ++end;
                        while (end < stem.size() && is_alnum(stem[end]))
                        {
                            ++end;
                        }
                    }
                }
                else
                {
                    end = i;
                }
            }
            else
            {
                for (const std::string_view word : {"BF16", "F16", "F32", "MXFP4_MOE", "MXFP4"})
                {
                    if (stem.compare(i, word.size(), word) == 0)
                    {
                        end = i + word.size();
                        break;
                    }
                }
            }
            if (end > i && (end == stem.size() || !is_alnum(stem[end])))
            {
                last = stem.substr(i, end - i);
                i = end; // continue after the token
            }
        }
        return last;
    }

    std::expected<ParsedLink, std::string> parse_store_link(std::string_view link)
    {
        while (!link.empty() && std::isspace(static_cast<unsigned char>(link.front())) != 0)
        {
            link.remove_prefix(1);
        }
        while (!link.empty() && std::isspace(static_cast<unsigned char>(link.back())) != 0)
        {
            link.remove_suffix(1);
        }
        if (link.empty())
        {
            return refuse("the link is empty");
        }
        if (link.size() > kMaxLinkBytes)
        {
            return refuse("the link is longer than " + std::to_string(kMaxLinkBytes) + " bytes");
        }
        for (const char c : link)
        {
            if (std::isspace(static_cast<unsigned char>(c)) != 0 || std::iscntrl(static_cast<unsigned char>(c)) != 0)
            {
                return refuse("the link contains whitespace or a control character");
            }
        }

        if (link.find("://") != std::string_view::npos)
        {
            return parse_url(link);
        }
        if (starts_with(link, "hf.co/"))
        {
            return parse_hf_reference(link);
        }

        // Ollama library reference: [<namespace>/]<name>[:<tag>]
        std::string_view name_part = link;
        std::string_view tag;
        bool has_tag = false;
        if (const std::size_t colon = link.find(':'); colon != std::string_view::npos)
        {
            name_part = link.substr(0, colon);
            tag = link.substr(colon + 1);
            has_tag = true;
        }
        const auto parts = split(name_part, '/');
        const bool shape_ok = (parts.size() == 1 || parts.size() == 2) &&
                              std::all_of(parts.begin(), parts.end(), [](std::string_view part) { return is_name_segment(part); }) &&
                              (!has_tag || is_name_segment(tag));
        if (!shape_ok)
        {
            return refuse("\"" + std::string(link) +
                          "\" is not a model link: use an Ollama name (qwen3:8b), hf.co/<user>/<repo>[:<quant>] or an https:// link");
        }
        ParsedLink parsed;
        parsed.kind = LinkKind::ollama_library;
        parsed.pull_ref = std::string(link);
        parsed.name = std::string(link);
        return parsed;
    }
} // namespace kaarne::ModelHost
