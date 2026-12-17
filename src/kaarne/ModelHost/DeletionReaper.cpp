// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/DeletionReaper.hpp"

#include "kaarne/ModelHost/MarksFolder.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <set>
#include <system_error>

// See DeletionReaper.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;

        constexpr std::uintmax_t kSmallFileCap = 1u << 20; // manifests, marks: 1 MiB is far beyond any real one

        [[nodiscard]] std::expected<std::string, std::string> read_small(const fs::path& path)
        {
            std::error_code ec;
            const auto size = fs::file_size(path, ec);
            if (ec)
            {
                return std::unexpected("cannot read " + utf8_string(path) + ": " + ec.message());
            }
            if (size > kSmallFileCap)
            {
                return std::unexpected(utf8_string(path) + " is larger than 1 MiB");
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("cannot open " + utf8_string(path));
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        [[nodiscard]] bool stem_char(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_' || c == '-';
        }

        [[nodiscard]] bool is_hex64(std::string_view text)
        {
            return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
        }

        [[nodiscard]] std::string ascii_lower(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        [[nodiscard]] std::string strip_latest(const std::string& ref)
        {
            constexpr std::string_view kLatest = ":latest";
            return ref.ends_with(kLatest) ? ref.substr(0, ref.size() - kLatest.size()) : ref;
        }

        // Every regular file under <store>/manifests.
        [[nodiscard]] std::expected<std::vector<fs::path>, std::string> manifest_files(const fs::path& store)
        {
            std::vector<fs::path> files;
            const fs::path root = store / "manifests";
            std::error_code ec;
            if (!fs::exists(root, ec))
            {
                return files;
            }
            fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
            if (ec)
            {
                return std::unexpected("cannot list " + utf8_string(root) + ": " + ec.message());
            }
            for (const fs::recursive_directory_iterator end; it != end; it.increment(ec))
            {
                if (ec)
                {
                    return std::unexpected("cannot list " + utf8_string(root) + ": " + ec.message());
                }
                std::error_code type_ec;
                if (it->is_regular_file(type_ec))
                {
                    files.push_back(it->path());
                }
            }
            if (ec)
            {
                return std::unexpected("cannot list " + utf8_string(root) + ": " + ec.message());
            }
            return files;
        }

        // The card file names S-1's lookup tries for a ref: <name>__<tag>.json, and <name>.json for the tag latest.
        [[nodiscard]] std::vector<std::string> card_files_for(const std::string& stem, const std::string& ref)
        {
            std::vector<std::string> files{stem + ".json"};
            constexpr std::string_view kLatestStem = "__latest";
            if (ref.ends_with(":latest") && stem.ends_with(kLatestStem))
            {
                files.push_back(stem.substr(0, stem.size() - kLatestStem.size()) + ".json");
            }
            return files;
        }

        [[nodiscard]] bool remove_inside(const fs::path& store, const fs::path& path, std::string& error)
        {
            if (!path_inside_store(store, path))
            {
                error = utf8_string(path) + " is not inside the store -- not touched";
                return false;
            }
            std::error_code ec;
            fs::remove(path, ec); // a missing file is not an error (false, no ec)
            if (ec)
            {
                error = "cannot delete " + utf8_string(path) + ": " + ec.message();
                return false;
            }
            return true;
        }

        // Removes the model's card files from the marks folder <store>/kaarne, by their fixed names (not a folder list taken
        // earlier). Every path removed passes the containment check first (remove_marks_file), and only a file that is
        // there is checked. the older folder under <store> is not touched (MarksFolder.hpp, THE OLD FOLDER).
        [[nodiscard]] bool remove_cards(const fs::path& store, const std::vector<std::string>& cards, std::string& error)
        {
            const auto inside = [&store](const fs::path& path) { return path_inside_store(store, path); };
            const fs::path dir = marks_dir(store);
            for (const auto& card : cards)
            {
                if (remove_marks_file(dir, card, inside, error) == MarkRemoval::failed)
                {
                    return false;
                }
            }
            return true;
        }

        struct ReadMark
        {
            std::string file;
            MarksFileRead read;
        };

        // Every *.delete-mark.json of the marks folder, each read by name. A folder that is not there adds nothing.
        [[nodiscard]] std::vector<ReadMark> read_marks_folder(const fs::path& dir)
        {
            std::vector<ReadMark> out;
            const auto names = list_marks_folder(dir, [](const std::string& file, const fs::directory_entry&) { return file.ends_with(kDeleteMarkSuffix); });
            for (const auto& file : names)
            {
                out.push_back(ReadMark{file, read_marks_file(dir, file, kSmallFileCap)});
            }
            return out;
        }

        // The mark as it is NOW, re-read where it was listed: the same model and the same markedAt as listed, or why not.
        // The read comes first; "gone" only when it is not there.
        [[nodiscard]] std::expected<fs::path, std::string> recheck_mark(const DeleteMark& listed)
        {
            const MarksFileRead read = read_marks_file(listed.dir, listed.file, kSmallFileCap);
            if (read.kind == MarksFileRead::Kind::absent)
            {
                return std::unexpected(std::string("it is gone (cancelled)"));
            }
            if (read.kind == MarksFileRead::Kind::error)
            {
                return std::unexpected(read.error);
            }
            const auto now = parse_delete_mark(read.text);
            if (!now)
            {
                return std::unexpected("it no longer parses (" + now.error() + ")");
            }
            if (now->name != listed.name || now->marked_at != listed.marked_at)
            {
                return std::unexpected("it was rewritten (now " + now->name + ", marked " + now->marked_at + ")");
            }
            return read.path;
        }
    } // namespace

    std::optional<std::chrono::system_clock::time_point> parse_utc_text(std::string_view text)
    {
        // YYYY-MM-DDTHH:MM:SSZ exactly.
        if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':' || text[19] != 'Z')
        {
            return std::nullopt;
        }
        const auto number = [&](std::size_t pos, std::size_t len) -> std::optional<int> {
            int value = 0;
            for (std::size_t i = pos; i < pos + len; ++i)
            {
                if (text[i] < '0' || text[i] > '9')
                {
                    return std::nullopt;
                }
                value = value * 10 + (text[i] - '0');
            }
            return value;
        };
        const auto y = number(0, 4), mo = number(5, 2), d = number(8, 2), h = number(11, 2), mi = number(14, 2), s = number(17, 2);
        if (!y || !mo || !d || !h || !mi || !s || *h > 23 || *mi > 59 || *s > 60)
        {
            return std::nullopt;
        }
        const std::chrono::year_month_day ymd{std::chrono::year{*y}, std::chrono::month{static_cast<unsigned>(*mo)},
            std::chrono::day{static_cast<unsigned>(*d)}};
        if (!ymd.ok())
        {
            return std::nullopt;
        }
        return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            std::chrono::sys_days{ymd} + std::chrono::hours{*h} + std::chrono::minutes{*mi} + std::chrono::seconds{*s});
    }

    std::string format_utc_text(std::chrono::system_clock::time_point at)
    {
        return Platform::utc_iso8601(at); // the one UTC formatter (Platform/Time.hpp)
    }

    std::string expected_store_ref(std::string_view pull_ref)
    {
        const std::size_t slash = pull_ref.rfind('/');
        const std::string_view last = slash == std::string_view::npos ? pull_ref : pull_ref.substr(slash + 1);
        std::string ref(pull_ref);
        if (last.find(':') == std::string_view::npos)
        {
            ref += ":latest";
        }
        return ref;
    }

    std::optional<std::string> card_stem_for_ref(std::string_view ref)
    {
        const std::size_t colon = ref.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= ref.size())
        {
            return std::nullopt;
        }
        const std::string_view path = ref.substr(0, colon);
        const std::string_view tag = ref.substr(colon + 1);
        const std::size_t slash = path.rfind('/');
        const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
        if (name.empty() || tag.find('/') != std::string_view::npos)
        {
            return std::nullopt;
        }
        std::string stem = std::string(name) + "__" + std::string(tag);
        if (!std::all_of(stem.begin(), stem.end(), stem_char) || stem.find("..") != std::string::npos || stem.front() == '.')
        {
            return std::nullopt;
        }
        return stem;
    }

    std::expected<DeleteMark, std::string> parse_delete_mark(std::string_view json_text)
    {
        const Json doc = Json::parse(json_text.begin(), json_text.end(), nullptr, false);
        if (doc.is_discarded() || !doc.is_object())
        {
            return std::unexpected(std::string("not a JSON object"));
        }
        for (const auto& [key, value] : doc.items())
        {
            (void)value;
            if (key != "schema" && key != "name" && key != "markedAt" && key != "markedBy")
            {
                return std::unexpected("unknown field \"" + key + "\"");
            }
        }
        const auto schema = doc.find("schema");
        if (schema == doc.end() || !schema->is_number_integer() || schema->get<long long>() != 1)
        {
            return std::unexpected(std::string("\"schema\" must be 1"));
        }
        DeleteMark mark;
        for (const auto& [key, out] : {std::pair<const char*, std::string*>{"name", &mark.name}, {"markedAt", &mark.marked_at}, {"markedBy", &mark.marked_by}})
        {
            const auto it = doc.find(key);
            if (it == doc.end() || !it->is_string() || it->get<std::string>().empty())
            {
                return std::unexpected(std::string("\"") + key + "\" must be a non-empty string");
            }
            *out = it->get<std::string>();
        }
        if (!parse_utc_text(mark.marked_at))
        {
            return std::unexpected(std::string("\"markedAt\" is not YYYY-MM-DDTHH:MM:SSZ"));
        }
        return mark;
    }

    std::string delete_mark_json(const DeleteMark& mark)
    {
        Json doc = Json::object();
        doc["schema"] = 1;
        doc["name"] = mark.name;
        doc["markedAt"] = mark.marked_at;
        doc["markedBy"] = mark.marked_by;
        return doc.dump(2) + "\n";
    }

    MarkList list_delete_marks(const fs::path& store, const MarksRaceHook& race)
    {
        const fs::path current = marks_dir(store);
        // <store>/kaarne only; the older folder under <store> is not read (MarksFolder.hpp, THE OLD FOLDER).
        if (race)
        {
            race(kRaceListBefore);
        }
        const std::vector<ReadMark> reads = read_marks_folder(current);
        MarkList list;
        const auto add = [&list](const ReadMark& entry, const fs::path& dir) {
            if (entry.read.kind == MarksFileRead::Kind::error)
            {
                list.problems.push_back(MarkProblem{entry.file, entry.read.error});
                return;
            }
            auto mark = parse_delete_mark(entry.read.text);
            if (!mark)
            {
                list.problems.push_back(MarkProblem{entry.file, mark.error()});
                return;
            }
            mark->file = entry.file;
            mark->dir = dir;
            list.marks.push_back(std::move(*mark));
        };
        for (const auto& entry : reads)
        {
            if (entry.read.kind != MarksFileRead::Kind::absent) // absent: removed since the listing
            {
                add(entry, current);
            }
        }
        // By file.
        std::stable_sort(list.marks.begin(), list.marks.end(), [](const DeleteMark& a, const DeleteMark& b) { return a.file < b.file; });
        std::stable_sort(list.problems.begin(), list.problems.end(), [](const MarkProblem& a, const MarkProblem& b) { return a.file < b.file; });
        return list;
    }

    MarkRemoval remove_mark(const fs::path& store, const DeleteMark& mark, bool inside_store, std::string& error)
    {
        // Removed from the folder it was listed in (MarksFolder.hpp).
        std::function<bool(const fs::path&)> inside;
        if (inside_store)
        {
            inside = [&store](const fs::path& path) { return path_inside_store(store, path); };
        }
        return remove_marks_file(mark.dir, mark.file, inside, error);
    }

    Json marked_for_deletion_json(const MarkList& marks)
    {
        Json out = Json::array();
        std::set<std::string> listed;
        for (const auto& mark : marks.marks)
        {
            if (!listed.insert(mark.name).second)
            {
                continue; // the same model marked in both folders
            }
            const auto at = parse_utc_text(mark.marked_at);
            out.push_back(Json{{"name", mark.name},
                {"markedAt", mark.marked_at},
                {"deleteAt", at ? Json(format_utc_text(*at + std::chrono::hours{kReapAfterHours})) : Json(nullptr)},
                {"markedBy", mark.marked_by}});
        }
        return out;
    }

    bool entry_names_model(const ServerEntry& entry, const StoreModel& model)
    {
        std::string named = entry.desired.model;
        if (named.empty())
        {
            return false;
        }
        if (named.starts_with(kStoreModelPrefix))
        {
            named = named.substr(kStoreModelPrefix.size());
        }
        const std::string ref = model.ref;
        if (named == ref || named == strip_latest(ref) || named == model.name || strip_latest(named) == strip_latest(ref))
        {
            return true;
        }
        if (!model.blob.empty() && named.find(model.blob) != std::string::npos)
        {
            return true;
        }
        if (!model.blob_path.empty())
        {
            const auto normal = [](const std::string& text) {
                std::string out = ascii_lower(utf8_string(path_from_utf8(text).lexically_normal()));
                std::replace(out.begin(), out.end(), '\\', '/');
                return out;
            };
            if (normal(named) == normal(model.blob_path))
            {
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> servers_naming(const HostConfig& config, const StoreModel& model)
    {
        std::vector<std::string> names;
        for (const auto& entry : config.servers)
        {
            if (entry_names_model(entry, model))
            {
                names.push_back(entry.name);
            }
        }
        return names;
    }

    std::expected<std::vector<std::string>, std::string> manifest_blobs(const fs::path& manifest)
    {
        auto text = read_small(manifest);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        const Json doc = Json::parse(*text, nullptr, false);
        if (doc.is_discarded() || !doc.is_object())
        {
            return std::unexpected(utf8_string(manifest) + ": not a JSON object");
        }
        std::vector<std::string> blobs;
        const auto add = [&](const Json& item) -> bool {
            if (!item.is_object())
            {
                return false;
            }
            const auto digest = item.find("digest");
            if (digest == item.end() || !digest->is_string())
            {
                return false;
            }
            const std::string text_digest = digest->get<std::string>();
            if (!text_digest.starts_with("sha256:") || !is_hex64(std::string_view(text_digest).substr(7)))
            {
                return false;
            }
            blobs.push_back("sha256-" + text_digest.substr(7));
            return true;
        };
        if (const auto config = doc.find("config"); config != doc.end() && !add(*config))
        {
            return std::unexpected(utf8_string(manifest) + ": \"config\" has no sha256 digest");
        }
        const auto layers = doc.find("layers");
        if (layers == doc.end() || !layers->is_array())
        {
            return std::unexpected(utf8_string(manifest) + ": no \"layers\" array");
        }
        for (const auto& layer : *layers)
        {
            if (!add(layer))
            {
                return std::unexpected(utf8_string(manifest) + ": a layer has no sha256 digest");
            }
        }
        return blobs;
    }

    bool path_inside_store(const fs::path& store, const fs::path& path)
    {
        std::error_code ec;
        const fs::path root = fs::weakly_canonical(store, ec);
        if (ec)
        {
            return false;
        }
        const fs::path target = fs::weakly_canonical(path, ec);
        if (ec)
        {
            return false;
        }
        auto r = root.begin();
        auto t = target.begin();
        for (; r != root.end(); ++r, ++t)
        {
            if (r->empty() && std::next(r) == root.end())
            {
                break; // a trailing separator on the root
            }
            if (t == target.end() || *r != *t)
            {
                return false;
            }
        }
        return t != target.end(); // strictly below the root
    }

    ReapResult reap_store(const fs::path& store, const std::optional<std::string>& config_text, std::chrono::system_clock::time_point now,
        const MarksRaceHook& race)
    {
        ReapResult result;
        const MarkList marks = list_delete_marks(store, race);
        if (race)
        {
            race(kRaceReapListed);
        }
        for (const auto& problem : marks.problems)
        {
            result.log.push_back("deletion mark " + problem.file + " cannot be read (" + problem.error + "); left as it is");
        }
        if (marks.marks.empty())
        {
            return result;
        }
        HostConfig config;
        if (config_text)
        {
            auto parsed = parse_host_config(*config_text);
            if (!parsed)
            {
                result.log.push_back("model-host.json does not parse (" + parsed.error()
                    + "); no model is deleted until it does -- the marks stay");
                return result;
            }
            config = std::move(*parsed);
        }
        std::optional<StoreIndex> index; // built once, only when a mark is due
        for (const auto& mark : marks.marks)
        {
            const auto marked_at = parse_utc_text(mark.marked_at);
            if (!marked_at || now - *marked_at < std::chrono::hours{kReapAfterHours})
            {
                continue;
            }
            const auto stem = card_stem_for_ref(mark.name);
            if (!stem || *stem + std::string(kDeleteMarkSuffix) != mark.file)
            {
                result.log.push_back("deletion mark " + mark.file + " names \"" + mark.name
                    + "\", which is not the model its file name stands for; nothing deleted, the mark stays");
                continue;
            }
            if (!index)
            {
                index = index_store(store);
            }
            if (!index->error.empty())
            {
                result.log.push_back("the store cannot be read (" + index->error + "); nothing deleted");
                return result;
            }
            const auto model = std::find_if(index->models.begin(), index->models.end(), [&](const StoreModel& m) { return m.ref == mark.name; });
            std::string error;
            // The mark may have been cancelled or rewritten since the listing: re-read it right before the first thing is
            // deleted.
            const auto recheck = [&]() -> bool {
                const auto still = recheck_mark(mark);
                if (!still)
                {
                    result.log.push_back(mark.name + ": the deletion mark " + mark.file + " is not as this pass listed it -- " + still.error()
                        + "; nothing deleted");
                }
                return still.has_value();
            };
            const auto remove_the_mark = [&]() {
                if (race)
                {
                    race(kRaceReapBeforeMarkRemove);
                }
                return remove_mark(store, mark, /*inside_store=*/true, error);
            };
            constexpr std::string_view kAlreadyGone = "the deletion mark was already gone (another process removed it)";
            if (model == index->models.end())
            {
                // The manifest is already gone (deleted by hand, or a pass that stopped after step 2): the card and the
                // mark are what is left of it.
                if (!recheck())
                {
                    continue;
                }
                if (!remove_cards(store, card_files_for(*stem, mark.name), error))
                {
                    result.log.push_back(mark.name + ": " + error + "; the mark stays");
                    continue;
                }
                switch (remove_the_mark())
                {
                case MarkRemoval::removed:
                    result.deleted.push_back(mark.name);
                    result.log.push_back(mark.name + ": no manifest left in the store; card and deletion mark removed");
                    break;
                case MarkRemoval::gone:
                    result.log.push_back(mark.name + ": no manifest left in the store; card removed; " + std::string(kAlreadyGone));
                    break;
                case MarkRemoval::failed:
                    result.log.push_back(mark.name + ": " + error + "; the mark stays");
                    break;
                }
                continue;
            }
            if (const auto users = servers_naming(config, *model); !users.empty())
            {
                std::string list;
                for (const auto& user : users)
                {
                    list += (list.empty() ? "" : ", ") + user;
                }
                switch (remove_the_mark())
                {
                case MarkRemoval::removed:
                    result.dropped.push_back(mark.name);
                    result.log.push_back(mark.name + ": server entry " + list + " names it now; the deletion mark is dropped and nothing is deleted");
                    break;
                case MarkRemoval::gone:
                    result.log.push_back(mark.name + ": server entry " + list + " names it now; nothing is deleted; " + std::string(kAlreadyGone));
                    break;
                case MarkRemoval::failed:
                    result.log.push_back(mark.name + ": named by server entry " + list + "; " + error);
                    break;
                }
                continue;
            }
            const fs::path manifest = store / "manifests" / path_from_utf8(model->manifest);
            auto own = manifest_blobs(manifest);
            if (!own)
            {
                result.log.push_back(mark.name + ": " + own.error() + "; nothing deleted, the mark stays");
                continue;
            }
            auto others = manifest_files(store);
            if (!others)
            {
                result.log.push_back(mark.name + ": " + others.error() + "; nothing deleted, the mark stays");
                continue;
            }
            std::set<std::string> shared;
            std::string unreadable;
            std::error_code eq_ec;
            for (const auto& other : *others)
            {
                if (fs::equivalent(other, manifest, eq_ec))
                {
                    continue;
                }
                auto blobs = manifest_blobs(other);
                if (!blobs)
                {
                    unreadable = blobs.error();
                    break;
                }
                shared.insert(blobs->begin(), blobs->end());
            }
            if (!unreadable.empty())
            {
                result.log.push_back(mark.name + ": cannot prove which blobs only it uses (" + unreadable + "); nothing deleted, the mark stays");
                continue;
            }
            // 1. the manifest (Ollama stops listing the model), 2. its exclusive blobs, 3. the card, 4. the mark.
            if (!recheck())
            {
                continue;
            }
            if (!remove_inside(store, manifest, error))
            {
                result.log.push_back(mark.name + ": " + error + "; the mark stays");
                continue;
            }
            bool ok = true;
            for (const auto& blob : *own)
            {
                if (shared.contains(blob))
                {
                    continue;
                }
                if (!remove_inside(store, store / "blobs" / blob, error))
                {
                    result.log.push_back(mark.name + ": " + error + "; the mark stays");
                    ok = false;
                    break;
                }
            }
            if (!ok)
            {
                continue;
            }
            if (!remove_cards(store, card_files_for(*stem, mark.name), error))
            {
                result.log.push_back(mark.name + ": " + error + "; the mark stays");
                continue;
            }
            const MarkRemoval removal = remove_the_mark();
            if (removal == MarkRemoval::failed)
            {
                result.log.push_back(mark.name + ": " + error);
                continue;
            }
            const auto exclusive = std::count_if(own->begin(), own->end(), [&](const std::string& b) { return !shared.contains(b); });
            index.reset(); // the store changed: a second mark for the same model (one per folder) must not see it again
            result.deleted.push_back(mark.name);
            if (removal == MarkRemoval::removed)
            {
                result.log.push_back(mark.name + ": deleted (manifest, " + std::to_string(exclusive) + " blob(s) no other model uses, card, deletion mark)");
            }
            else
            {
                result.log.push_back(mark.name + ": deleted (manifest, " + std::to_string(exclusive) + " blob(s) no other model uses, card); "
                    + std::string(kAlreadyGone));
            }
        }
        return result;
    }

    DeletionReaper::DeletionReaper(DeletionReaperOptions options) : options_(std::move(options))
    {
    }

    std::optional<ReapResult> DeletionReaper::tick()
    {
        const auto now_steady = Orchestrator::Clock::now();
        if (last_ && now_steady - *last_ < options_.interval)
        {
            return std::nullopt;
        }
        last_ = now_steady;
        const auto store = options_.store ? options_.store() : std::nullopt;
        if (!store)
        {
            return std::nullopt;
        }
        std::optional<std::string> config_text;
        {
            std::error_code ec;
            if (fs::exists(options_.config_path, ec))
            {
                std::ifstream in(options_.config_path, std::ios::binary);
                if (!in)
                {
                    if (options_.log)
                    {
                        options_.log("model store reaper: cannot read " + utf8_string(options_.config_path) + "; nothing deleted");
                    }
                    return std::nullopt;
                }
                config_text = std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
        }
        ReapResult result = reap_store(*store, config_text, options_.now ? options_.now() : std::chrono::system_clock::now());
        if (options_.log)
        {
            for (const auto& line : result.log)
            {
                options_.log("model store reaper: " + line);
            }
        }
        return result;
    }
} // namespace kaarne::ModelHost
