// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Store.hpp"

#include "kaarne/ModelHost/Gguf.hpp"
#include "kaarne/ModelHost/MarksFolder.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::uintmax_t kManifestCapBytes = 1u << 20; // 1 MiB (a real manifest is < 2 KB)
        constexpr std::uintmax_t kCardCapBytes = 256u << 10;
        constexpr std::uintmax_t kConfigCapBytes = 1u << 20;
        constexpr std::string_view kPartialMarker = "-partial";

        [[nodiscard]] std::expected<std::string, std::string> read_text_bounded(const fs::path& path, std::uintmax_t cap)
        {
            std::error_code ec;
            const auto size = fs::file_size(path, ec);
            if (ec)
            {
                return std::unexpected("cannot read " + kaarne::utf8_string(path) + ": " + ec.message());
            }
            if (size > cap)
            {
                return std::unexpected("file is larger than the " + std::to_string(cap) + "-byte cap");
            }
            std::ifstream file(path, std::ios::binary);
            if (!file)
            {
                return std::unexpected("cannot open " + kaarne::utf8_string(path));
            }
            std::string text(static_cast<std::size_t>(size), '\0');
            file.read(text.data(), static_cast<std::streamsize>(size));
            if (!file && size > 0)
            {
                return std::unexpected("cannot read " + kaarne::utf8_string(path));
            }
            return text;
        }

        [[nodiscard]] bool is_hex(char c)
        {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }

        [[nodiscard]] bool is_hex64(std::string_view text)
        {
            return text.size() == 64 && std::all_of(text.begin(), text.end(), is_hex);
        }

        [[nodiscard]] bool is_blob_name(std::string_view text)
        {
            return text.size() == 7 + 64 && text.substr(0, 7) == "sha256-" && is_hex64(text.substr(7));
        }

        // ---- card ---------------------------------------------------------------------------------------------

        using Json = nlohmann::json;

        [[nodiscard]] std::expected<std::string, std::string> card_string(const Json& object, const char* key, bool required)
        {
            const auto it = object.find(key);
            if (it == object.end())
            {
                if (required)
                {
                    return std::unexpected(std::string("missing key \"") + key + "\"");
                }
                return std::string();
            }
            if (!it->is_string())
            {
                return std::unexpected(std::string("key \"") + key + "\" must be a string");
            }
            return it->get<std::string>();
        }

        [[nodiscard]] std::expected<std::int64_t, std::string> card_int(const Json& value, const char* key)
        {
            if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX)))
            {
                return std::unexpected(std::string("key \"") + key + "\" must be an integer");
            }
            const auto number = value.get<std::int64_t>();
            if (number < 0)
            {
                return std::unexpected(std::string("key \"") + key + "\" must not be negative");
            }
            return number;
        }

        [[nodiscard]] bool one_of(const std::string& value, std::initializer_list<std::string_view> allowed)
        {
            return std::any_of(allowed.begin(), allowed.end(), [&](std::string_view option) { return value == option; });
        }

        // ---- manifest -----------------------------------------------------------------------------------------

        struct Layer
        {
            std::string media_type;
            std::string blob;         // sha256-<hex>
            std::int64_t size = 0;
        };

        // Strict minimal reader: only layers[].mediaType / digest / size are looked at; every other key is ignored.
        [[nodiscard]] std::expected<std::vector<Layer>, std::string> parse_manifest(std::string_view text)
        {
            const Json root = Json::parse(text.begin(), text.end(), nullptr, false);
            if (root.is_discarded() || !root.is_object())
            {
                return std::unexpected("manifest is not a JSON object");
            }
            const auto layers_it = root.find("layers");
            if (layers_it == root.end() || !layers_it->is_array())
            {
                return std::unexpected("manifest has no \"layers\" array");
            }
            std::vector<Layer> layers;
            for (const auto& entry : *layers_it)
            {
                if (!entry.is_object())
                {
                    return std::unexpected("a layers[] entry is not an object");
                }
                const auto media = entry.find("mediaType");
                const auto digest = entry.find("digest");
                const auto size = entry.find("size");
                if (media == entry.end() || !media->is_string())
                {
                    return std::unexpected("a layer has no string \"mediaType\"");
                }
                if (digest == entry.end() || !digest->is_string())
                {
                    return std::unexpected("a layer has no string \"digest\"");
                }
                const std::string digest_text = digest->get<std::string>();
                if (digest_text.size() != 7 + 64 || digest_text.compare(0, 7, "sha256:") != 0 || !is_hex64(std::string_view(digest_text).substr(7)))
                {
                    return std::unexpected("a layer digest is not sha256:<64 hex>");
                }
                Layer layer;
                layer.media_type = media->get<std::string>();
                layer.blob = "sha256-" + digest_text.substr(7);
                if (size != entry.end())
                {
                    if (!size->is_number_integer() ||
                        (size->is_number_unsigned() ? size->get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX)
                                                    : size->get<std::int64_t>() < 0))
                    {
                        return std::unexpected("a layer \"size\" is not a non-negative integer");
                    }
                    layer.size = size->get<std::int64_t>();
                }
                layers.push_back(std::move(layer));
            }
            return layers;
        }

        struct ManifestKey
        {
            std::string ref;
            std::string origin_kind;
            std::string card_name; // the <name> of kaarne/<name>__<tag>.json
            std::string tag;
            bool ok = false;
        };

        [[nodiscard]] ManifestKey key_for(const std::vector<std::string>& parts)
        {
            ManifestKey key;
            if (parts.size() < 3)
            {
                return key;
            }
            const std::string& host = parts.front();
            const std::string& name = parts[parts.size() - 2];
            const std::string& tag = parts.back();
            std::string middle; // the namespace parts between host and name
            for (std::size_t i = 1; i + 2 < parts.size(); ++i)
            {
                middle += (middle.empty() ? "" : "/") + parts[i];
            }
            key.card_name = name;
            key.tag = tag;
            if (host == "registry.ollama.ai")
            {
                key.origin_kind = "ollama-library";
                key.ref = ((middle.empty() || middle == "library") ? "" : middle + "/") + name + ":" + tag;
            }
            else if (host == "hf.co" && parts.size() == 4)
            {
                key.origin_kind = "hf-repo";
                key.ref = "hf.co/" + middle + "/" + name + ":" + tag;
            }
            else
            {
                key.origin_kind = "other";
                key.ref = host + "/" + (middle.empty() ? "" : middle + "/") + name + ":" + tag;
            }
            key.ok = true;
            return key;
        }

    } // namespace

    // ---- public: card ---------------------------------------------------------------------------------------

    std::expected<StoreCard, std::string> parse_card(std::string_view json_text)
    {
        const Json root = Json::parse(json_text.begin(), json_text.end(), nullptr, false);
        if (root.is_discarded() || !root.is_object())
        {
            return std::unexpected("card is not a JSON object");
        }
        static constexpr std::array<std::string_view, 13> kKeys{"schema", "name", "origin", "blob", "sizeBytes", "quant", "maxContext",
            "toolTemplate", "license", "addedAt", "addedBy", "runtimes", "defaults"};
        for (const auto& [key, value] : root.items())
        {
            (void)value;
            if (std::find(kKeys.begin(), kKeys.end(), key) == kKeys.end())
            {
                return std::unexpected("unknown key \"" + key + "\"");
            }
        }

        StoreCard card;
        const auto schema = root.find("schema");
        if (schema == root.end() || !schema->is_number_integer() || schema->get<std::int64_t>() != 1)
        {
            return std::unexpected("key \"schema\" must be the integer 1");
        }
        card.schema = 1;

        auto name = card_string(root, "name", true);
        if (!name)
        {
            return std::unexpected(name.error());
        }
        if (name->empty())
        {
            return std::unexpected("key \"name\" must not be empty");
        }
        card.name = std::move(*name);

        const auto origin = root.find("origin");
        if (origin == root.end() || !origin->is_object())
        {
            return std::unexpected("key \"origin\" must be an object");
        }
        for (const auto& [key, value] : origin->items())
        {
            (void)value;
            if (key != "kind" && key != "ref")
            {
                return std::unexpected("unknown key \"origin." + key + "\"");
            }
        }
        auto origin_kind = card_string(*origin, "kind", true);
        auto origin_ref = card_string(*origin, "ref", true);
        if (!origin_kind)
        {
            return std::unexpected("origin: " + origin_kind.error());
        }
        if (!origin_ref)
        {
            return std::unexpected("origin: " + origin_ref.error());
        }
        if (!one_of(*origin_kind, {"ollama-library", "hf-repo", "url"}))
        {
            return std::unexpected("key \"origin.kind\" must be ollama-library, hf-repo or url");
        }
        card.origin_kind = std::move(*origin_kind);
        card.origin_ref = std::move(*origin_ref);

        auto blob = card_string(root, "blob", true);
        if (!blob)
        {
            return std::unexpected(blob.error());
        }
        if (!is_blob_name(*blob))
        {
            return std::unexpected("key \"blob\" must be sha256-<64 lowercase hex>");
        }
        card.blob = std::move(*blob);

        const auto size = root.find("sizeBytes");
        if (size == root.end())
        {
            return std::unexpected("missing key \"sizeBytes\"");
        }
        auto size_bytes = card_int(*size, "sizeBytes");
        if (!size_bytes)
        {
            return std::unexpected(size_bytes.error());
        }
        card.size_bytes = *size_bytes;

        for (const char* key : {"quant", "license", "addedAt", "addedBy"})
        {
            if (!root.contains(key))
            {
                continue;
            }
            auto text = card_string(root, key, false);
            if (!text)
            {
                return std::unexpected(text.error());
            }
            const std::string key_name = key;
            (key_name == "quant" ? card.quant : key_name == "license" ? card.license : key_name == "addedAt" ? card.added_at : card.added_by) =
                std::move(*text);
        }
        if (const auto it = root.find("maxContext"); it != root.end())
        {
            auto value = card_int(*it, "maxContext");
            if (!value)
            {
                return std::unexpected(value.error());
            }
            card.max_context = *value;
        }
        if (const auto it = root.find("toolTemplate"); it != root.end())
        {
            if (!it->is_boolean())
            {
                return std::unexpected("key \"toolTemplate\" must be a boolean");
            }
            card.tool_template = it->get<bool>();
        }
        if (const auto it = root.find("runtimes"); it != root.end())
        {
            if (!it->is_array())
            {
                return std::unexpected("key \"runtimes\" must be an array");
            }
            for (const auto& entry : *it)
            {
                if (!entry.is_string() || !one_of(entry.get<std::string>(), {"ollama", "llama_server"}))
                {
                    return std::unexpected("key \"runtimes\" may only hold \"ollama\" and \"llama_server\"");
                }
                card.runtimes.push_back(entry.get<std::string>());
            }
        }
        if (const auto it = root.find("defaults"); it != root.end())
        {
            if (!it->is_object())
            {
                return std::unexpected("key \"defaults\" must be an object");
            }
            for (const auto& [key, value] : it->items())
            {
                if (key != "runtime")
                {
                    return std::unexpected("unknown key \"defaults." + key + "\"");
                }
                if (!value.is_object())
                {
                    return std::unexpected("key \"defaults.runtime\" must be an object");
                }
                card.defaults_runtime = value;
            }
        }
        return card;
    }

    const char* to_string(ModelState state)
    {
        switch (state)
        {
        case ModelState::ready:
            return "ready";
        case ModelState::downloading:
            return "downloading";
        case ModelState::unusable:
            return "unusable";
        case ModelState::card_invalid:
            return "card-invalid";
        }
        return "unusable";
    }

    // ---- public: index --------------------------------------------------------------------------------------

    StoreIndex index_store(const fs::path& store)
    {
        StoreIndex index;
        index.path = kaarne::utf8_string(store);

        std::error_code ec;
        if (!fs::is_directory(store, ec))
        {
            index.error = ec ? "cannot read the model store: " + ec.message() : "the model store is not a directory";
            return index;
        }

        // used / free
        {
            std::error_code walk_ec;
            fs::recursive_directory_iterator it(store, fs::directory_options::skip_permission_denied, walk_ec);
            const fs::recursive_directory_iterator end;
            for (; !walk_ec && it != end; it.increment(walk_ec))
            {
                std::error_code entry_ec;
                if (it->is_regular_file(entry_ec) && !entry_ec)
                {
                    const auto size = it->file_size(entry_ec);
                    if (!entry_ec)
                    {
                        index.used_bytes += static_cast<std::int64_t>(size);
                    }
                }
            }
            std::error_code space_ec;
            const auto space = fs::space(store, space_ec);
            if (!space_ec)
            {
                index.free_bytes = static_cast<std::int64_t>(space.available);
            }
        }

        // blobs: name -> size, and the partials by the blob they belong to
        std::map<std::string, std::int64_t> blob_sizes;
        std::map<std::string, std::int64_t> partial_bytes_by_blob;
        std::map<std::string, std::vector<std::string>> partial_files_by_blob;
        {
            std::error_code walk_ec;
            for (fs::directory_iterator it(store / "blobs", fs::directory_options::skip_permission_denied, walk_ec), end;
                 !walk_ec && it != end; it.increment(walk_ec))
            {
                std::error_code entry_ec;
                if (!it->is_regular_file(entry_ec) || entry_ec)
                {
                    continue;
                }
                const auto size = it->file_size(entry_ec);
                if (entry_ec)
                {
                    continue;
                }
                const std::string name = kaarne::utf8_string(it->path().filename());
                if (const std::size_t at = name.find(kPartialMarker); at != std::string::npos)
                {
                    const std::string base = name.substr(0, at);
                    partial_bytes_by_blob[base] += static_cast<std::int64_t>(size);
                    partial_files_by_blob[base].push_back(name);
                }
                else
                {
                    blob_sizes[name] = static_cast<std::int64_t>(size);
                }
            }
        }

        // cards: file name -> {the marks folder it is read from, consumed?}. <store>/kaarne only; an older binary's
        // the older folder under <store> is not read (MarksFolder.hpp, THE OLD FOLDER).
        struct CardFile
        {
            fs::path dir;
            bool consumed = false;
        };
        std::map<std::string, CardFile> card_files;
        {
            const fs::path marks_folder = marks_dir(store);
            const auto names = list_marks_folder(marks_folder, [](const std::string&, const fs::directory_entry& entry) {
                std::error_code entry_ec;
                return entry.is_regular_file(entry_ec) && !entry_ec && entry.path().extension() == ".json";
            });
            for (const auto& name : names)
            {
                card_files.insert_or_assign(name, CardFile{marks_folder, false});
            }
        }
        // read_marks_file reads first (MarksFolder.hpp).
        const auto read_card = [](const fs::path& dir, const std::string& file) -> std::expected<std::string, std::string> {
            MarksFileRead read = read_marks_file(dir, file, kCardCapBytes);
            switch (read.kind)
            {
            case MarksFileRead::Kind::ok: return std::move(read.text);
            case MarksFileRead::Kind::error: return std::unexpected(std::move(read.error));
            case MarksFileRead::Kind::absent: break;
            }
            return std::unexpected("cannot read " + kaarne::utf8_string(dir / kaarne::path_from_utf8(file)) + ": it is gone");
        };

        std::set<std::string> referenced_blobs;
        const fs::path manifests = store / "manifests";
        std::vector<fs::path> manifest_files;
        {
            std::error_code walk_ec;
            fs::recursive_directory_iterator it(manifests, fs::directory_options::skip_permission_denied, walk_ec);
            const fs::recursive_directory_iterator end;
            for (; !walk_ec && it != end; it.increment(walk_ec))
            {
                std::error_code entry_ec;
                if (it->is_regular_file(entry_ec) && !entry_ec)
                {
                    manifest_files.push_back(it->path());
                }
            }
        }
        std::sort(manifest_files.begin(), manifest_files.end());

        for (const auto& manifest_path : manifest_files)
        {
            std::error_code rel_ec;
            const fs::path relative = fs::relative(manifest_path, manifests, rel_ec);
            std::vector<std::string> parts;
            for (const auto& part : relative)
            {
                parts.push_back(kaarne::utf8_string(part));
            }
            const ManifestKey key = key_for(parts);

            StoreModel model;
            for (const auto& part : parts)
            {
                model.manifest += (model.manifest.empty() ? "" : "/") + part;
            }
            model.ref = key.ok ? key.ref : model.manifest;
            model.name = model.ref;
            model.origin_kind = key.ok ? key.origin_kind : "other";
            model.origin_ref = model.ref;

            auto text = read_text_bounded(manifest_path, kManifestCapBytes);
            auto layers = text ? parse_manifest(*text) : std::unexpected(text.error());
            if (!key.ok)
            {
                model.state = ModelState::unusable;
                model.detail = "unexpected manifest path (expected <host>/<namespace>/<name>/<tag>)";
                index.models.push_back(std::move(model));
                continue;
            }
            if (!layers)
            {
                model.state = ModelState::unusable;
                model.detail = "manifest: " + layers.error();
                index.models.push_back(std::move(model));
                continue;
            }

            std::vector<Layer> model_layers;
            for (const auto& layer : *layers)
            {
                if (layer.media_type == kOllamaModelMediaType) // any other mediaType (template, params, license, ...) is ignored
                {
                    model_layers.push_back(layer);
                }
            }
            for (const auto& layer : model_layers)
            {
                referenced_blobs.insert(layer.blob);
            }
            model.serves_via = model_layers.size() == 1 ? std::vector<std::string>{"ollama", "llama_server"}
                                                          : std::vector<std::string>{"ollama"};
            if (model_layers.empty())
            {
                model.serves_via.clear();
                model.state = ModelState::unusable;
                model.detail = "the manifest has no model layer";
            }
            else
            {
                model.blob = model_layers.front().blob;
                model.blob_path = kaarne::utf8_string(store / "blobs" / model.blob);
                for (const auto& layer : model_layers)
                {
                    model.size_bytes += layer.size;
                    if (const auto partial = partial_bytes_by_blob.find(layer.blob); partial != partial_bytes_by_blob.end())
                    {
                        model.partial_bytes += partial->second;
                    }
                }
            }

            // state from the blobs
            if (!model_layers.empty())
            {
                bool any_partial = false;
                std::string missing;
                std::string mismatch;
                for (const auto& layer : model_layers)
                {
                    if (partial_bytes_by_blob.contains(layer.blob))
                    {
                        any_partial = true;
                    }
                    const auto present = blob_sizes.find(layer.blob);
                    if (present == blob_sizes.end())
                    {
                        if (missing.empty())
                        {
                            missing = layer.blob;
                        }
                    }
                    else if (layer.size > 0 && present->second != layer.size && mismatch.empty())
                    {
                        mismatch = layer.blob + " is " + std::to_string(present->second) + " bytes, the manifest says " + std::to_string(layer.size);
                    }
                }
                if (any_partial)
                {
                    model.state = ModelState::downloading;
                    model.detail = "a -partial blob is present (" + std::to_string(model.partial_bytes) + " of " +
                                   std::to_string(model.size_bytes) + " bytes)";
                }
                else if (!missing.empty())
                {
                    model.state = ModelState::unusable;
                    model.detail = "model blob " + missing + " is missing";
                }
                else if (!mismatch.empty())
                {
                    model.state = ModelState::unusable;
                    model.detail = "model blob " + mismatch;
                }
            }

            // card
            std::optional<StoreCard> card;
            {
                std::vector<std::string> candidates{key.card_name + "__" + key.tag + ".json"};
                if (key.tag == "latest")
                {
                    candidates.push_back(key.card_name + ".json");
                }
                for (const auto& candidate : candidates)
                {
                    const auto file = card_files.find(candidate);
                    if (file == card_files.end())
                    {
                        continue;
                    }
                    file->second.consumed = true;
                    model.card_present = true;
                    auto card_text = read_card(file->second.dir, candidate);
                    auto parsed = card_text ? parse_card(*card_text) : std::unexpected(card_text.error());
                    if (parsed)
                    {
                        card = std::move(*parsed);
                    }
                    else
                    {
                        model.card_error = candidate + ": " + parsed.error();
                    }
                    break;
                }
            }
            if (card)
            {
                model.name = card->name;
                model.origin_kind = card->origin_kind;
                model.origin_ref = card->origin_ref;
                model.quant = card->quant;
                model.max_context = card->max_context;
                model.tool_template = card->tool_template;
                model.license = card->license;
                if (!model.blob.empty() && card->blob != model.blob && model.state != ModelState::downloading)
                {
                    model.state = ModelState::unusable;
                    model.detail = "the card names blob " + card->blob + " but the manifest names " + model.blob;
                }
            }
            else if (!model.card_error.empty() && model.state == ModelState::ready)
            {
                model.state = ModelState::card_invalid;
                model.detail = model.card_error;
            }

            // header: fills what the card did not give (and the layer count); only a complete blob is read
            if (!model.blob.empty() && blob_sizes.contains(model.blob) && model.state != ModelState::downloading)
            {
                auto header = read_gguf_header(kaarne::path_from_utf8(model.blob_path));
                if (header)
                {
                    if (!model.quant && header->quant)
                    {
                        model.quant = header->quant;
                    }
                    if (!model.max_context && header->context_length)
                    {
                        model.max_context = static_cast<std::int64_t>(*header->context_length);
                    }
                    if (!model.tool_template && header->has_chat_template)
                    {
                        model.tool_template = header->tool_template;
                    }
                    if (header->block_count)
                    {
                        model.layers = static_cast<std::int64_t>(*header->block_count);
                    }
                }
                else if (!model.quant || !model.max_context)
                {
                    model.header_error = header.error();
                }
            }
            index.models.push_back(std::move(model));
        }

        std::sort(index.models.begin(), index.models.end(), [](const StoreModel& a, const StoreModel& b) { return a.ref < b.ref; });

        for (const auto& [base, files] : partial_files_by_blob)
        {
            if (!referenced_blobs.contains(base))
            {
                for (const auto& file : files)
                {
                    index.unreferenced_partials.push_back(file);
                }
            }
        }
        std::sort(index.unreferenced_partials.begin(), index.unreferenced_partials.end());

        for (const auto& [file, card_file] : card_files)
        {
            if (card_file.consumed)
            {
                continue;
            }
            StoreCardProblem orphan;
            orphan.file = file;
            auto card_text = read_card(card_file.dir, file);
            auto parsed = card_text ? parse_card(*card_text) : std::unexpected(card_text.error());
            if (!parsed)
            {
                orphan.error = parsed.error();
            }
            index.orphan_cards.push_back(std::move(orphan));
        }
        return index;
    }

    // ---- public: JSON ---------------------------------------------------------------------------------------

    namespace
    {
        template <typename T>
        [[nodiscard]] Json optional_json(const std::optional<T>& value)
        {
            return value ? Json(*value) : Json(nullptr);
        }

        [[nodiscard]] Json text_or_null(const std::string& text)
        {
            return text.empty() ? Json(nullptr) : Json(text);
        }
    } // namespace

    Json to_json(const StoreModel& model)
    {
        return {{"name", model.name},
            {"ref", model.ref},
            {"origin", {{"kind", model.origin_kind}, {"ref", model.origin_ref}}},
            {"manifest", model.manifest},
            {"blob", text_or_null(model.blob)},
            {"blobPath", text_or_null(model.blob_path)},
            {"sizeBytes", model.size_bytes},
            {"partialBytes", model.partial_bytes},
            {"quant", optional_json(model.quant)},
            {"maxContext", optional_json(model.max_context)},
            {"layers", optional_json(model.layers)},
            {"toolTemplate", optional_json(model.tool_template)},
            {"license", optional_json(model.license)},
            {"servesVia", model.serves_via},
            {"state", to_string(model.state)},
            {"detail", text_or_null(model.detail)},
            {"cardPresent", model.card_present},
            {"cardError", text_or_null(model.card_error)},
            {"headerError", text_or_null(model.header_error)}};
    }

    Json to_json(const StoreIndex& index)
    {
        Json models = Json::array();
        for (const auto& model : index.models)
        {
            models.push_back(to_json(model));
        }
        Json orphans = Json::array();
        for (const auto& orphan : index.orphan_cards)
        {
            orphans.push_back({{"file", orphan.file}, {"error", text_or_null(orphan.error)}});
        }
        return {{"path", index.path},
            {"error", text_or_null(index.error)},
            {"models", std::move(models)},
            {"unreferencedPartials", index.unreferenced_partials},
            {"orphanCards", std::move(orphans)},
            {"usedBytes", index.used_bytes},
            {"freeBytes", index.free_bytes < 0 ? Json(nullptr) : Json(index.free_bytes)}};
    }

    // ---- public: which store --------------------------------------------------------------------------------

    std::optional<fs::path> resolve_model_store(const StoreSources& sources)
    {
        const auto from_file = [](const fs::path& file, const char* key) -> std::optional<fs::path> {
            if (file.empty())
            {
                return std::nullopt;
            }
            auto text = read_text_bounded(file, kConfigCapBytes);
            if (!text)
            {
                return std::nullopt;
            }
            const Json root = Json::parse(text->begin(), text->end(), nullptr, false);
            if (root.is_discarded() || !root.is_object())
            {
                return std::nullopt;
            }
            const auto it = root.find(key);
            if (it == root.end() || !it->is_string() || it->get<std::string>().empty())
            {
                return std::nullopt;
            }
            return kaarne::path_from_utf8(it->get<std::string>());
        };
        // The file first: model-host.json is the device's single truth (pull and managed Ollama read nothing else).
        if (auto host = from_file(sources.model_host_json, "modelStore"))
        {
            return host;
        }
        if (sources.env_value && !sources.env_value->empty())
        {
            return kaarne::path_from_utf8(*sources.env_value);
        }
        return from_file(sources.config_json, "model_store");
    }

    std::optional<fs::path> resolve_model_store_for(
        const fs::path& model_host_json, const fs::path& config_json, const StoreEnvLookup& env)
    {
        return resolve_model_store(StoreSources{env ? env("KAARNE_MODEL_STORE") : std::nullopt, model_host_json, config_json});
    }
} // namespace kaarne::ModelHost
