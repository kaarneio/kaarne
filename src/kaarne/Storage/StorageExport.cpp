// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/StorageExport.hpp"

#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/Identity.hpp"
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkChangeCounter.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <utility>

// See StorageExport.hpp for the
// format and the import contract. Layout of this file: value encoding, the
// catalog (the only dialect-specific SQL), the two layouts' readers/writers,
// export, import.

namespace kaarne::Storage
{
    namespace
    {
        using Json = nlohmann::ordered_json;

        [[nodiscard]] Error invalid(std::string message)
        {
            return Error{.code = kExportInvalid, .message = std::move(message)};
        }

        // ---- value encoding ------------------------------------------------

        constexpr std::string_view kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        [[nodiscard]] std::string base64_encode(std::string_view in)
        {
            std::string out;
            out.reserve(((in.size() + 2) / 3) * 4);
            std::size_t i = 0;
            for (; i + 2 < in.size(); i += 3)
            {
                const auto n = (static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16) |
                               (static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8) |
                               static_cast<unsigned>(static_cast<unsigned char>(in[i + 2]));
                out += kB64[(n >> 18) & 63];
                out += kB64[(n >> 12) & 63];
                out += kB64[(n >> 6) & 63];
                out += kB64[n & 63];
            }
            if (i < in.size())
            {
                auto n = static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16;
                if (i + 1 < in.size())
                {
                    n |= static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8;
                }
                out += kB64[(n >> 18) & 63];
                out += kB64[(n >> 12) & 63];
                out += i + 1 < in.size() ? kB64[(n >> 6) & 63] : '=';
                out += '=';
            }
            return out;
        }

        [[nodiscard]] std::optional<std::string> base64_decode(std::string_view in)
        {
            if (in.size() % 4 != 0)
            {
                return std::nullopt;
            }
            std::string out;
            out.reserve(in.size() / 4 * 3);
            for (std::size_t i = 0; i < in.size(); i += 4)
            {
                unsigned n = 0;
                int pad = 0;
                for (std::size_t k = 0; k < 4; ++k)
                {
                    const char c = in[i + k];
                    unsigned v = 0;
                    if (c == '=' && i + 4 == in.size() && k >= 2)
                    {
                        ++pad;
                    }
                    else
                    {
                        const auto at = kB64.find(c);
                        if (at == std::string_view::npos || pad > 0)
                        {
                            return std::nullopt;
                        }
                        v = static_cast<unsigned>(at);
                    }
                    n = (n << 6) | v;
                }
                out += static_cast<char>((n >> 16) & 0xFF);
                if (pad < 2)
                {
                    out += static_cast<char>((n >> 8) & 0xFF);
                }
                if (pad < 1)
                {
                    out += static_cast<char>(n & 0xFF);
                }
            }
            return out;
        }

        // Strict UTF-8 (no overlongs, no surrogates, <= U+10FFFF) -- what a JSON
        // string can carry and nlohmann's strict dump accepts.
        [[nodiscard]] bool valid_utf8(std::string_view s)
        {
            std::size_t i = 0;
            while (i < s.size())
            {
                const auto c = static_cast<unsigned char>(s[i]);
                if (c < 0x80)
                {
                    ++i;
                    continue;
                }
                std::size_t len = 0;
                std::uint32_t cp = 0;
                if ((c & 0xE0) == 0xC0)
                {
                    len = 2;
                    cp = c & 0x1F;
                }
                else if ((c & 0xF0) == 0xE0)
                {
                    len = 3;
                    cp = c & 0x0F;
                }
                else if ((c & 0xF8) == 0xF0)
                {
                    len = 4;
                    cp = c & 0x07;
                }
                else
                {
                    return false;
                }
                if (i + len > s.size())
                {
                    return false;
                }
                for (std::size_t k = 1; k < len; ++k)
                {
                    const auto cc = static_cast<unsigned char>(s[i + k]);
                    if ((cc & 0xC0) != 0x80)
                    {
                        return false;
                    }
                    cp = (cp << 6) | (cc & 0x3F);
                }
                if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
                    (cp >= 0xD800 && cp <= 0xDFFF))
                {
                    return false;
                }
                i += len;
            }
            return true;
        }

        [[nodiscard]] Json text_value(std::string text)
        {
            if (valid_utf8(text))
            {
                return Json(std::move(text));
            }
            return Json{{"$text", base64_encode(text)}};
        }

        [[nodiscard]] Json real_value(double v)
        {
            if (std::isnan(v))
            {
                return Json{{"$real", "nan"}};
            }
            if (std::isinf(v))
            {
                return Json{{"$real", v > 0 ? "inf" : "-inf"}};
            }
            return Json(v);
        }

        // How a column's value is read: the SQLite storage class (typeof) or a
        // Postgres declared type folded onto the same four kinds.
        enum class ValueKind
        {
            Null,
            Integer,
            Real,
            Text,
            Blob,
        };

        [[nodiscard]] ValueKind kind_of_sqlite_typeof(std::string_view t)
        {
            if (t == "integer")
            {
                return ValueKind::Integer;
            }
            if (t == "real")
            {
                return ValueKind::Real;
            }
            if (t == "blob")
            {
                return ValueKind::Blob;
            }
            if (t == "null")
            {
                return ValueKind::Null;
            }
            return ValueKind::Text;
        }

        [[nodiscard]] ValueKind kind_of_declared_type(std::string type)
        {
            std::transform(type.begin(), type.end(), type.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            if (type.find("BYTEA") != std::string::npos || type.find("BLOB") != std::string::npos)
            {
                return ValueKind::Blob;
            }
            if (type.find("INT") != std::string::npos)
            {
                return ValueKind::Integer;
            }
            if (type.find("DOUBLE") != std::string::npos || type.find("REAL") != std::string::npos || type.find("FLOAT") != std::string::npos ||
                type.find("NUMERIC") != std::string::npos)
            {
                return ValueKind::Real;
            }
            return ValueKind::Text;
        }

        [[nodiscard]] Json read_value(const Statement& stmt, int index, ValueKind kind)
        {
            if (kind == ValueKind::Null || stmt.column_is_null(index))
            {
                return Json(nullptr);
            }
            switch (kind)
            {
            case ValueKind::Integer:
                return Json(stmt.column_int64(index));
            case ValueKind::Real:
                return real_value(stmt.column_double(index));
            case ValueKind::Blob:
                return Json{{"$blob", base64_encode(stmt.column_blob(index))}};
            case ValueKind::Text:
            case ValueKind::Null:
                break;
            }
            return text_value(stmt.column_text(index));
        }

        // Binds one exported value. A malformed value is kExportInvalid.
        // `as_blob`: the target column is declared BLOB/BYTEA -- a plain string goes in as its bytes.
        [[nodiscard]] std::expected<void, Error> bind_value(Statement& stmt, int index, const Json& v, std::string_view where, bool as_blob)
        {
            if (v.is_null())
            {
                return stmt.bind_null(index);
            }
            if (as_blob && v.is_string())
            {
                return stmt.bind_blob(index, v.get_ref<const std::string&>());
            }
            if (v.is_number_integer())
            {
                return stmt.bind(index, v.get<std::int64_t>());
            }
            if (v.is_number_float())
            {
                return stmt.bind(index, v.get<double>());
            }
            if (v.is_string())
            {
                return stmt.bind(index, std::string_view(v.get_ref<const std::string&>()));
            }
            if (v.is_object() && v.size() == 1 && v.begin().value().is_string())
            {
                const std::string& key = v.begin().key();
                const std::string& payload = v.begin().value().get_ref<const std::string&>();
                if (key == "$blob" || key == "$text")
                {
                    auto bytes = base64_decode(payload);
                    if (!bytes)
                    {
                        return std::unexpected(invalid(std::string(where) + ": " + key + " is not valid base64"));
                    }
                    return key == "$blob" ? stmt.bind_blob(index, *bytes) : stmt.bind(index, std::string_view(*bytes));
                }
                if (key == "$real")
                {
                    if (payload == "nan")
                    {
                        return stmt.bind(index, std::nan(""));
                    }
                    if (payload == "inf" || payload == "-inf")
                    {
                        return stmt.bind(index, payload == "inf" ? HUGE_VAL : -HUGE_VAL);
                    }
                }
            }
            return std::unexpected(invalid(std::string(where) + ": unsupported value " + v.dump()));
        }

        [[nodiscard]] std::string dump_line(const Json& j)
        {
            // Every string was checked by valid_utf8 (or base64'd), so strict never throws here.
            return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::strict);
        }

        // ---- the catalog (the only dialect-specific SQL) ----------------------

        [[nodiscard]] bool plain_identifier(std::string_view s)
        {
            if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
            {
                return false;
            }
            return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
        }

        [[nodiscard]] std::string quote_ident(std::string_view identifier)
        {
            return "\"" + std::string(identifier) + "\"";
        }

        template <std::size_t N>
        [[nodiscard]] std::expected<std::vector<std::array<std::string, N>>, Error> query_rows(Database& db, const std::string& sql,
                                                                                               const std::vector<std::string>& binds = {})
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < binds.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), std::string_view(binds[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::vector<std::array<std::string, N>> out;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                std::array<std::string, N> values;
                for (std::size_t i = 0; i < N; ++i)
                {
                    values[i] = stmt->column_text(static_cast<int>(i));
                }
                out.push_back(std::move(values));
            }
        }

        [[nodiscard]] std::expected<std::int64_t, Error> count_rows(Database& db, std::string_view table)
        {
            auto stmt = Statement::create(db, "SELECT count(*) FROM " + quote_ident(table));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }

        struct ColumnInfo
        {
            std::string name;
            std::string type;
            int pk = 0; // 1-based position in the primary key, 0 = not in it
        };

        struct TableInfo
        {
            std::string name;
            std::vector<ColumnInfo> columns; // logical columns, declaration order
            std::string order_by;            // the insertion-order key
        };

        struct Catalog
        {
            std::vector<TableInfo> tables;    // load order (FK parents first)
            std::vector<std::string> skipped; // engine-owned / engine-internal tables
        };

        // Every base table's name, sorted (the sqlite_master view on Postgres).
        [[nodiscard]] std::expected<std::vector<std::string>, Error> table_names(Database& db)
        {
            auto rows = query_rows<1>(db, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name");
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::vector<std::string> out;
            for (auto& r : *rows)
            {
                out.push_back(std::move(r[0]));
            }
            return out;
        }

        // The referenced tables of `table`'s foreign keys.
        [[nodiscard]] std::expected<std::set<std::string>, Error> referenced_tables(Database& db, const std::string& table)
        {
            std::set<std::string> out;
            if (db.dialect() == Dialect::Sqlite)
            {
                // pragma_foreign_key_list columns: id, seq, table, from, to, on_update, on_delete, match.
                auto rows = query_rows<3>(db, "SELECT id, seq, \"table\" FROM pragma_foreign_key_list(?)", {table});
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                for (auto& r : *rows)
                {
                    out.insert(r[2]);
                }
                return out;
            }
            auto rows = query_rows<1>(db,
                                      "SELECT r.relname FROM pg_constraint c JOIN pg_class t ON t.oid = c.conrelid "
                                      "JOIN pg_class r ON r.oid = c.confrelid JOIN pg_namespace n ON n.oid = t.relnamespace "
                                      "WHERE c.contype = 'f' AND n.nspname = current_schema() AND t.relname = ?",
                                      {table});
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            for (auto& r : *rows)
            {
                out.insert(r[0]);
            }
            return out;
        }

        [[nodiscard]] std::string upper(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return s;
        }

        // The insertion-order key of `info`: SQLite rowid (none on a WITHOUT ROWID table), Postgres' hidden
        // identity `seq` (a rowid table's, PgSchema.hpp); else the primary key, else every column.
        [[nodiscard]] std::expected<std::string, Error> order_key(Database& db, const TableInfo& info)
        {
            std::vector<std::pair<int, std::string>> pk;
            for (const auto& c : info.columns)
            {
                if (c.pk > 0)
                {
                    pk.emplace_back(c.pk, quote_ident(c.name));
                }
            }
            std::sort(pk.begin(), pk.end());
            if (db.dialect() == Dialect::Sqlite)
            {
                auto sql = query_rows<1>(db, "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = ?", {info.name});
                if (!sql)
                {
                    return std::unexpected(sql.error());
                }
                const bool without_rowid = !sql->empty() && upper((*sql)[0][0]).find("WITHOUT ROWID") != std::string::npos;
                if (!without_rowid)
                {
                    return std::string("rowid");
                }
            }
            else
            {
                const bool logical_seq =
                    std::any_of(info.columns.begin(), info.columns.end(), [](const ColumnInfo& c) { return c.name == "seq"; });
                auto hidden = db.column_exists(info.name, "seq");
                if (!hidden)
                {
                    return std::unexpected(hidden.error());
                }
                if (*hidden && !logical_seq)
                {
                    return std::string("seq");
                }
            }
            std::string out;
            if (pk.empty())
            {
                for (const auto& c : info.columns)
                {
                    pk.emplace_back(0, quote_ident(c.name));
                }
            }
            for (const auto& [_, name] : pk)
            {
                out += (out.empty() ? "" : ", ") + name;
            }
            return out;
        }

        // The tables an export carries, their logical columns, in load order.
        [[nodiscard]] std::expected<Catalog, Error> read_catalog(Database& db)
        {
            auto names = table_names(db);
            if (!names)
            {
                return std::unexpected(names.error());
            }
            SearchIndex& engine = search_index(db);
            Catalog catalog;
            std::map<std::string, TableInfo> infos;
            for (const auto& name : *names)
            {
                if (name.starts_with("sqlite_") || engine.is_engine_table(name))
                {
                    catalog.skipped.push_back(name);
                    continue;
                }
                if (!plain_identifier(name))
                {
                    return std::unexpected(invalid("table name \"" + name + "\" is not a plain identifier"));
                }
                auto cols = query_rows<3>(db, "SELECT name, type, pk FROM pragma_table_info(?) ORDER BY cid", {name});
                if (!cols)
                {
                    return std::unexpected(cols.error());
                }
                TableInfo info{.name = name};
                for (auto& c : *cols)
                {
                    if (!plain_identifier(c[0]))
                    {
                        return std::unexpected(invalid("column \"" + c[0] + "\" of table " + name + " is not a plain identifier"));
                    }
                    info.columns.push_back(ColumnInfo{.name = std::move(c[0]), .type = std::move(c[1]), .pk = std::atoi(c[2].c_str())});
                }
                if (info.columns.empty())
                {
                    return std::unexpected(invalid("table " + name + " has no columns in pragma_table_info"));
                }
                infos.emplace(name, std::move(info));
            }

            // Load order: Kahn over the foreign-key graph (self references ignored), alphabetical among the
            // ready; a cycle (question <-> question_proposal) is broken at its alphabetically first table.
            // The import does not DEPEND on this order (see StorageExport.hpp step 4) -- it is the natural one.
            std::map<std::string, std::set<std::string>> parents;
            for (const auto& [name, _] : infos)
            {
                auto refs = referenced_tables(db, name);
                if (!refs)
                {
                    return std::unexpected(refs.error());
                }
                for (const auto& r : *refs)
                {
                    if (r != name && infos.contains(r))
                    {
                        parents[name].insert(r);
                    }
                }
            }
            std::set<std::string> remaining;
            for (const auto& [name, _] : infos)
            {
                remaining.insert(name);
            }
            while (!remaining.empty())
            {
                std::optional<std::string> next;
                for (const auto& name : remaining)
                {
                    const auto& ps = parents[name];
                    if (std::none_of(ps.begin(), ps.end(), [&](const std::string& p) { return remaining.contains(p); }))
                    {
                        next = name;
                        break;
                    }
                }
                if (!next)
                {
                    next = *remaining.begin(); // a cycle: break it deterministically
                }
                remaining.erase(*next);
                TableInfo info = std::move(infos.at(*next));
                auto key = order_key(db, info);
                if (!key)
                {
                    return std::unexpected(key.error());
                }
                info.order_by = std::move(*key);
                catalog.tables.push_back(std::move(info));
            }
            return catalog;
        }

        // ---- layouts -----------------------------------------------------------

        [[nodiscard]] std::filesystem::path partial_path(const std::filesystem::path& p)
        {
            return path_from_utf8(utf8_string(p) + ".partial");
        }

        // One section (a table or a corpus) being written.
        class ExportWriter
        {
        public:
            virtual ~ExportWriter() = default;
            [[nodiscard]] virtual std::expected<void, Error> begin_section(std::string_view kind, std::string_view name) = 0;
            [[nodiscard]] virtual std::expected<void, Error> write(const Json& value) = 0;
            [[nodiscard]] virtual std::expected<void, Error> end_section() = 0;
            [[nodiscard]] virtual std::expected<void, Error> finish(const Json& manifest) = 0;
        };

        [[nodiscard]] std::expected<void, Error> stream_ok(const std::ofstream& out, const std::filesystem::path& path)
        {
            if (!out)
            {
                return std::unexpected(invalid("could not write " + utf8_string(path)));
            }
            return {};
        }

        class DirectoryWriter final : public ExportWriter
        {
        public:
            explicit DirectoryWriter(std::filesystem::path dir) : dir_(std::move(dir)) {}

            std::expected<void, Error> begin_section(std::string_view kind, std::string_view name) override
            {
                const auto sub = dir_ / (kind == "table" ? "tables" : "search");
                std::error_code ec;
                std::filesystem::create_directories(sub, ec);
                path_ = sub / path_from_utf8(std::string(name) + ".jsonl");
                out_.open(path_, std::ios::binary | std::ios::trunc);
                return stream_ok(out_, path_);
            }

            std::expected<void, Error> write(const Json& value) override
            {
                out_ << dump_line(value) << '\n';
                return stream_ok(out_, path_);
            }

            std::expected<void, Error> end_section() override
            {
                out_.close();
                return stream_ok(out_, path_);
            }

            std::expected<void, Error> finish(const Json& manifest) override
            {
                // Written last, through a rename: its presence means the export is complete.
                const auto final_path = dir_ / "manifest.json";
                const auto tmp = partial_path(final_path);
                {
                    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                    out << manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::strict) << '\n';
                    out.close();
                    if (auto r = stream_ok(out, tmp); !r)
                    {
                        return r;
                    }
                }
                std::error_code ec;
                std::filesystem::rename(tmp, final_path, ec);
                if (ec)
                {
                    return std::unexpected(invalid("could not write " + utf8_string(final_path) + ": " + ec.message()));
                }
                return {};
            }

        private:
            std::filesystem::path dir_;
            std::filesystem::path path_;
            std::ofstream out_;
        };

        class FileWriter final : public ExportWriter
        {
        public:
            explicit FileWriter(std::filesystem::path file) : file_(std::move(file)), tmp_(partial_path(file_))
            {
                out_.open(tmp_, std::ios::binary | std::ios::trunc);
            }

            ~FileWriter() override
            {
                if (!finished_)
                {
                    out_.close();
                    std::error_code ec;
                    std::filesystem::remove(tmp_, ec);
                }
            }

            std::expected<void, Error> begin_section(std::string_view kind, std::string_view name) override
            {
                kind_ = std::string(kind);
                name_ = std::string(name);
                return stream_ok(out_, tmp_);
            }

            std::expected<void, Error> write(const Json& value) override
            {
                Json line = Json::object();
                if (kind_ == "table")
                {
                    line["table"] = name_;
                    line["row"] = value;
                }
                else
                {
                    line["search"] = name_;
                    line["doc"] = value;
                }
                out_ << dump_line(line) << '\n';
                return stream_ok(out_, tmp_);
            }

            std::expected<void, Error> end_section() override { return stream_ok(out_, tmp_); }

            std::expected<void, Error> finish(const Json& manifest) override
            {
                out_ << dump_line(Json{{"manifest", manifest}}) << '\n';
                out_.close();
                if (auto r = stream_ok(out_, tmp_); !r)
                {
                    return r;
                }
                std::error_code ec;
                std::filesystem::rename(tmp_, file_, ec);
                if (ec)
                {
                    return std::unexpected(invalid("could not write " + utf8_string(file_) + ": " + ec.message()));
                }
                finished_ = true;
                return {};
            }

        private:
            std::filesystem::path file_;
            std::filesystem::path tmp_;
            std::ofstream out_;
            std::string kind_;
            std::string name_;
            bool finished_ = false;
        };

        // Reads the sections in the export's own order: every table (manifest order), then every corpus.
        using SectionVisitor = std::function<std::expected<void, Error>(std::string_view kind, std::string_view name, const Json& value)>;

        [[nodiscard]] std::expected<Json, Error> parse_line(const std::string& line, const std::string& where)
        {
            Json j = Json::parse(line, nullptr, false);
            if (j.is_discarded())
            {
                return std::unexpected(invalid(where + ": not a JSON line"));
            }
            return j;
        }

        [[nodiscard]] std::expected<void, Error> read_jsonl(const std::filesystem::path& path, const std::function<std::expected<void, Error>(const Json&, const std::string&)>& visit)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected(invalid("could not read " + utf8_string(path)));
            }
            std::string line;
            std::size_t n = 0;
            while (std::getline(in, line))
            {
                ++n;
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.empty())
                {
                    continue;
                }
                const std::string where = utf8_string(path) + ":" + std::to_string(n);
                auto j = parse_line(line, where);
                if (!j)
                {
                    return std::unexpected(j.error());
                }
                if (auto r = visit(*j, where); !r)
                {
                    return r;
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> visit_sections(const std::filesystem::path& source, const ExportManifest& manifest,
                                                                const SectionVisitor& visit)
        {
            if (export_is_single_file(source))
            {
                return read_jsonl(source, [&](const Json& j, const std::string& where) -> std::expected<void, Error> {
                    if (j.contains("manifest"))
                    {
                        return {};
                    }
                    if (j.contains("table") && j.contains("row") && j["table"].is_string())
                    {
                        return visit("table", j["table"].get_ref<const std::string&>(), j["row"]);
                    }
                    if (j.contains("search") && j.contains("doc") && j["search"].is_string())
                    {
                        return visit("search", j["search"].get_ref<const std::string&>(), j["doc"]);
                    }
                    return std::unexpected(invalid(where + ": neither a table row, a search document nor the manifest"));
                });
            }
            for (const auto& t : manifest.tables)
            {
                const auto path = source / "tables" / path_from_utf8(t.name + ".jsonl");
                if (auto r = read_jsonl(path, [&](const Json& j, const std::string&) { return visit("table", t.name, j); }); !r)
                {
                    return r;
                }
            }
            for (const auto& c : manifest.search)
            {
                const auto path = source / "search" / path_from_utf8(c.corpus + ".jsonl");
                if (auto r = read_jsonl(path, [&](const Json& j, const std::string&) { return visit("search", c.corpus, j); }); !r)
                {
                    return r;
                }
            }
            return {};
        }

        // ---- manifest <-> JSON ---------------------------------------------------

        [[nodiscard]] Json manifest_to_json(const ExportManifest& m)
        {
            Json out = Json::object();
            out["format"] = m.format;
            out["format_version"] = m.format_version;
            out["schema_version"] = m.schema_version;
            out["backend"] = m.backend;
            out["created_at"] = m.created_at;
            out["total_rows"] = m.total_rows();
            out["total_documents"] = m.total_documents();
            Json tables = Json::array();
            for (const auto& t : m.tables)
            {
                tables.push_back(Json{{"name", t.name}, {"rows", t.rows}, {"columns", t.columns}});
            }
            out["tables"] = std::move(tables);
            Json search = Json::array();
            for (const auto& c : m.search)
            {
                search.push_back(Json{{"corpus", c.corpus}, {"documents", c.documents}, {"fields", c.fields}});
            }
            out["search"] = std::move(search);
            out["skipped"] = m.skipped;
            return out;
        }

        [[nodiscard]] std::expected<ExportManifest, Error> manifest_from_json(const Json& j, const std::string& where)
        {
            const auto bad = [&](const std::string& what) { return std::unexpected(invalid(where + ": " + what)); };
            if (!j.is_object())
            {
                return bad("the manifest is not a JSON object");
            }
            if (!j.contains("format") || j["format"] != std::string(kExportFormat))
            {
                return bad("not a Kaarne storage export (format is not \"" + std::string(kExportFormat) + "\")");
            }
            if (!j.contains("format_version") || !j["format_version"].is_number_integer() || j["format_version"].get<int>() != kExportFormatVersion)
            {
                return bad("unsupported export format_version (this Kaarne reads " + std::to_string(kExportFormatVersion) + ")");
            }
            if (!j.contains("schema_version") || !j["schema_version"].is_number_integer())
            {
                return bad("the manifest has no schema_version");
            }
            ExportManifest m;
            m.schema_version = j["schema_version"].get<int>();
            m.backend = j.value("backend", std::string{});
            m.created_at = j.value("created_at", std::string{});
            if (!j.contains("tables") || !j["tables"].is_array() || !j.contains("search") || !j["search"].is_array())
            {
                return bad("the manifest has no tables/search arrays");
            }
            std::set<std::string> seen;
            for (const auto& t : j["tables"])
            {
                if (!t.is_object() || !t.contains("name") || !t["name"].is_string() || !t.contains("rows") || !t["rows"].is_number_integer() ||
                    !t.contains("columns") || !t["columns"].is_array())
                {
                    return bad("a malformed tables[] entry");
                }
                ExportTable table{.name = t["name"].get<std::string>(), .rows = t["rows"].get<std::int64_t>()};
                if (!plain_identifier(table.name) || !seen.insert(table.name).second || table.rows < 0)
                {
                    return bad("tables[] entry \"" + table.name + "\" is not a unique plain identifier with rows >= 0");
                }
                for (const auto& c : t["columns"])
                {
                    if (!c.is_string() || !plain_identifier(c.get_ref<const std::string&>()))
                    {
                        return bad("table " + table.name + " has a column that is not a plain identifier");
                    }
                    table.columns.push_back(c.get<std::string>());
                }
                m.tables.push_back(std::move(table));
            }
            for (const auto& c : j["search"])
            {
                if (!c.is_object() || !c.contains("corpus") || !c["corpus"].is_string() || !c.contains("documents") ||
                    !c["documents"].is_number_integer() || !parse_search_corpus(c["corpus"].get_ref<const std::string&>()))
                {
                    return bad("a malformed search[] entry");
                }
                ExportCorpus corpus{.corpus = c["corpus"].get<std::string>(), .documents = c["documents"].get<std::int64_t>()};
                for (const auto& f : search_corpus_fields(*parse_search_corpus(corpus.corpus)))
                {
                    corpus.fields.emplace_back(f.name);
                }
                m.search.push_back(std::move(corpus));
            }
            if (j.contains("skipped") && j["skipped"].is_array())
            {
                for (const auto& s : j["skipped"])
                {
                    if (s.is_string())
                    {
                        m.skipped.push_back(s.get<std::string>());
                    }
                }
            }
            return m;
        }

        // A read transaction for the export's snapshot; always rolled back.
        class ReadSnapshot
        {
        public:
            explicit ReadSnapshot(Database& db) : db_(db) {}
            ReadSnapshot(const ReadSnapshot&) = delete;
            ReadSnapshot& operator=(const ReadSnapshot&) = delete;
            ~ReadSnapshot()
            {
                if (open_)
                {
                    (void)db_.connection().rollback();
                }
            }

            [[nodiscard]] std::expected<void, Error> begin()
            {
                if (auto r = db_.connection().begin(TxMode::Deferred); !r)
                {
                    return r;
                }
                open_ = true;
                if (db_.dialect() == Dialect::Postgres)
                {
                    // One snapshot for every statement of the export (READ COMMITTED takes one per statement).
                    return db_.execute("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY");
                }
                return {};
            }

        private:
            Database& db_;
            bool open_ = false;
        };

        [[nodiscard]] std::string select_list(Database& db, const TableInfo& info)
        {
            std::string out;
            for (const auto& c : info.columns)
            {
                out += (out.empty() ? "" : ", ") + quote_ident(c.name);
                if (db.dialect() == Dialect::Sqlite)
                {
                    out += ", typeof(" + quote_ident(c.name) + ")";
                }
            }
            return out;
        }

        // ---- import helpers ---------------------------------------------------------

        // Per-table row counts of a FRESH ensure_schema (its seed rows): what an "empty" target holds.
        [[nodiscard]] std::expected<std::map<std::string, std::int64_t>, Error> fresh_schema_counts()
        {
            auto fresh = Database::create(":memory:");
            if (!fresh)
            {
                return std::unexpected(fresh.error());
            }
            if (auto r = ensure_schema(*fresh); !r)
            {
                return std::unexpected(r.error());
            }
            auto catalog = read_catalog(*fresh);
            if (!catalog)
            {
                return std::unexpected(catalog.error());
            }
            std::map<std::string, std::int64_t> out;
            for (const auto& t : catalog->tables)
            {
                auto n = count_rows(*fresh, t.name);
                if (!n)
                {
                    return std::unexpected(n.error());
                }
                out[t.name] = *n;
            }
            return out;
        }

        struct PgForeignKey
        {
            std::string table;
            std::string name;
            std::string definition;
        };

        [[nodiscard]] std::expected<std::vector<PgForeignKey>, Error> pg_foreign_keys(Database& db)
        {
            auto rows = query_rows<3>(db,
                                      "SELECT t.relname, c.conname, pg_get_constraintdef(c.oid) FROM pg_constraint c "
                                      "JOIN pg_class t ON t.oid = c.conrelid JOIN pg_namespace n ON n.oid = t.relnamespace "
                                      "WHERE c.contype = 'f' AND n.nspname = current_schema() ORDER BY t.relname, c.conname");
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::vector<PgForeignKey> out;
            for (auto& r : *rows)
            {
                out.push_back(PgForeignKey{.table = std::move(r[0]), .name = std::move(r[1]), .definition = std::move(r[2])});
            }
            return out;
        }

        // Postgres BY DEFAULT identity columns (explicit ids were loaded into them) of the loaded tables.
        [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error> pg_identity_columns(Database& db)
        {
            auto rows = query_rows<2>(db,
                                      "SELECT c.relname, a.attname FROM pg_attribute a JOIN pg_class c ON c.oid = a.attrelid "
                                      "JOIN pg_namespace n ON n.oid = c.relnamespace "
                                      "WHERE n.nspname = current_schema() AND a.attidentity = 'd' AND a.attnum > 0 AND NOT a.attisdropped "
                                      "ORDER BY c.relname, a.attname");
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::vector<std::pair<std::string, std::string>> out;
            for (auto& r : *rows)
            {
                out.emplace_back(std::move(r[0]), std::move(r[1]));
            }
            return out;
        }

        // A prepared INSERT for one table, reused for every row of it.
        struct TableLoader
        {
            const ExportTable* table = nullptr;
            std::optional<Statement> insert;
            std::vector<bool> blob; // per manifest column: the TARGET column is declared BLOB/BYTEA
            std::int64_t loaded = 0;
        };

        // One corpus being re-fed; file lines are batched per contiguous file_id run.
        struct CorpusLoader
        {
            SearchCorpus corpus = SearchCorpus::Symbols;
            std::int64_t loaded = 0;
            std::optional<std::int64_t> file_id;
            std::vector<std::pair<std::int64_t, std::string>> lines;
        };

        [[nodiscard]] std::expected<void, Error> flush_file_lines(Database& db, CorpusLoader& loader)
        {
            if (!loader.file_id || loader.lines.empty())
            {
                return {};
            }
            std::vector<FileLineDocument> docs;
            docs.reserve(loader.lines.size());
            for (const auto& [line_no, text] : loader.lines)
            {
                docs.push_back(FileLineDocument{.line_no = line_no, .text = text});
            }
            auto r = search_index(db).index_file_lines(db, *loader.file_id, docs);
            loader.lines.clear();
            loader.file_id.reset();
            return r;
        }

        [[nodiscard]] std::expected<std::string, Error> doc_text(const Json& doc, std::string_view field, const std::string& where)
        {
            if (!doc.contains(field))
            {
                return std::unexpected(invalid(where + ": a document without its \"" + std::string(field) + "\" field"));
            }
            const Json& v = doc[std::string(field)];
            if (v.is_null())
            {
                return std::string();
            }
            if (v.is_string())
            {
                return v.get<std::string>();
            }
            if (v.is_number_integer())
            {
                return std::to_string(v.get<std::int64_t>());
            }
            if (v.is_object() && v.contains("$text") && v["$text"].is_string())
            {
                auto bytes = base64_decode(v["$text"].get_ref<const std::string&>());
                if (bytes)
                {
                    return *bytes;
                }
            }
            return std::unexpected(invalid(where + ": field \"" + std::string(field) + "\" is not text"));
        }

        [[nodiscard]] std::expected<void, Error> load_document(Database& db, CorpusLoader& loader, const Json& doc, const std::string& where)
        {
            if (!doc.is_object())
            {
                return std::unexpected(invalid(where + ": a search document is not a JSON object"));
            }
            std::vector<std::string> f;
            for (const auto& field : search_corpus_fields(loader.corpus))
            {
                auto t = doc_text(doc, field.name, where);
                if (!t)
                {
                    return std::unexpected(t.error());
                }
                f.push_back(std::move(*t));
            }
            SearchIndex& engine = search_index(db);
            ++loader.loaded;
            switch (loader.corpus)
            {
            case SearchCorpus::Symbols:
                return engine.index_symbol(
                    db, SymbolSearchDocument{.symbol_id = f[0], .name = f[1], .qualified_name = f[2], .signature = f[3], .body = f[4]});
            case SearchCorpus::Memories:
                return engine.index_memory(db, f[0], f[1], f[2]);
            case SearchCorpus::Work:
                return engine.index_work(db, f[0], f[1], f[2], f[3]);
            case SearchCorpus::FileLines:
            {
                std::int64_t file_id = 0;
                std::int64_t line_no = 0;
                try
                {
                    file_id = std::stoll(f[0]);
                    line_no = std::stoll(f[1]);
                }
                catch (...)
                {
                    return std::unexpected(invalid(where + ": file_id/line_no are not integers"));
                }
                if (loader.file_id && *loader.file_id != file_id)
                {
                    if (auto r = flush_file_lines(db, loader); !r)
                    {
                        return r;
                    }
                }
                loader.file_id = file_id;
                loader.lines.emplace_back(line_no, std::move(f[2]));
                return {};
            }
            }
            return {};
        }

        [[nodiscard]] std::string mismatch_list(const std::vector<std::string>& items)
        {
            std::string out;
            for (std::size_t i = 0; i < items.size() && i < 8; ++i)
            {
                out += (i == 0 ? "" : ", ") + items[i];
            }
            if (items.size() > 8)
            {
                out += ", ... (" + std::to_string(items.size()) + " in all)";
            }
            return out;
        }
    } // namespace

    std::int64_t ExportManifest::total_rows() const
    {
        std::int64_t n = 0;
        for (const auto& t : tables)
        {
            n += t.rows;
        }
        return n;
    }

    std::int64_t ExportManifest::total_documents() const
    {
        std::int64_t n = 0;
        for (const auto& c : search)
        {
            n += c.documents;
        }
        return n;
    }

    bool export_is_single_file(const std::filesystem::path& path)
    {
        std::string ext = utf8_string(path.extension());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ext == ".jsonl";
    }

    std::string export_manifest_json(const ExportManifest& manifest, int indent)
    {
        return manifest_to_json(manifest).dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
    }

    std::expected<ExportManifest, Error> export_database(Database& db, const std::filesystem::path& destination)
    {
        const bool single_file = export_is_single_file(destination);
        std::error_code ec;
        if (single_file)
        {
            if (std::filesystem::exists(destination, ec))
            {
                return std::unexpected(invalid("refusing to overwrite " + utf8_string(destination) + " (an export never replaces a file)"));
            }
            if (!destination.parent_path().empty())
            {
                std::filesystem::create_directories(destination.parent_path(), ec);
            }
        }
        else if (std::filesystem::exists(destination, ec))
        {
            if (!std::filesystem::is_directory(destination, ec) || !std::filesystem::is_empty(destination, ec))
            {
                return std::unexpected(invalid("refusing to export into " + utf8_string(destination) + ": it exists and is not an empty directory"));
            }
        }
        else if (!std::filesystem::create_directories(destination, ec) || ec)
        {
            return std::unexpected(invalid("could not create " + utf8_string(destination) + (ec ? ": " + ec.message() : std::string())));
        }

        ReadSnapshot snapshot(db);
        if (auto r = snapshot.begin(); !r)
        {
            return std::unexpected(r.error());
        }
        // Either name: an export reads a database at its own version and never migrates it.
        if (auto meta = meta_table(db); !meta || !*meta)
        {
            return std::unexpected(meta ? invalid("the source is not a Kaarne database (no kaarne_meta table)") : meta.error());
        }
        auto version = schema_version(db);
        if (!version)
        {
            return std::unexpected(version.error());
        }
        auto catalog = read_catalog(db);
        if (!catalog)
        {
            return std::unexpected(catalog.error());
        }

        ExportManifest manifest;
        manifest.schema_version = *version;
        manifest.backend = std::string(dialect_name(db.dialect()));
        manifest.created_at = Platform::utc_iso8601_now();
        manifest.skipped = catalog->skipped;

        std::unique_ptr<ExportWriter> writer;
        if (single_file)
        {
            writer = std::make_unique<FileWriter>(destination);
        }
        else
        {
            writer = std::make_unique<DirectoryWriter>(destination);
        }

        for (const TableInfo& info : catalog->tables)
        {
            ExportTable table{.name = info.name};
            std::vector<ValueKind> declared;
            for (const auto& c : info.columns)
            {
                table.columns.push_back(c.name);
                declared.push_back(kind_of_declared_type(c.type));
            }
            if (auto r = writer->begin_section("table", info.name); !r)
            {
                return std::unexpected(r.error());
            }
            auto stmt = Statement::create(db, "SELECT " + select_list(db, info) + " FROM " + quote_ident(info.name) + " ORDER BY " + info.order_by);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            const bool sqlite = db.dialect() == Dialect::Sqlite;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                Json obj = Json::object();
                for (std::size_t i = 0; i < info.columns.size(); ++i)
                {
                    const int at = sqlite ? static_cast<int>(2 * i) : static_cast<int>(i);
                    ValueKind kind = sqlite ? kind_of_sqlite_typeof(stmt->column_text(at + 1)) : declared[i];
                    if (declared[i] == ValueKind::Blob && kind != ValueKind::Null)
                    {
                        // A BLOB column is bytes on every engine: SQLite lets a store bind TEXT into one
                        // (IndexFile stores file content that way), Postgres' bytea cannot hold a text
                        // value. One canonical form -- the same bytes as {"$blob": ...} -- keeps every
                        // leg's export identical.
                        kind = ValueKind::Blob;
                    }
                    obj[info.columns[i].name] = read_value(*stmt, at, kind);
                }
                if (auto r = writer->write(obj); !r)
                {
                    return std::unexpected(r.error());
                }
                ++table.rows;
            }
            if (auto r = writer->end_section(); !r)
            {
                return std::unexpected(r.error());
            }
            manifest.tables.push_back(std::move(table));
        }

        SearchIndex& engine = search_index(db);
        for (const SearchCorpus corpus : kSearchCorpora)
        {
            ExportCorpus out{.corpus = std::string(search_corpus_name(corpus))};
            const auto fields = search_corpus_fields(corpus);
            for (const auto& f : fields)
            {
                out.fields.emplace_back(f.name);
            }
            if (auto r = writer->begin_section("search", out.corpus); !r)
            {
                return std::unexpected(r.error());
            }
            auto walked = engine.for_each_document(db, corpus, [&](std::vector<std::string>&& values) -> std::expected<void, Error> {
                Json doc = Json::object();
                for (std::size_t i = 0; i < fields.size() && i < values.size(); ++i)
                {
                    if (fields[i].integer)
                    {
                        try
                        {
                            doc[std::string(fields[i].name)] = std::stoll(values[i]);
                            continue;
                        }
                        catch (...)
                        {
                            // not a number after all: kept as text below
                        }
                    }
                    doc[std::string(fields[i].name)] = text_value(std::move(values[i]));
                }
                ++out.documents;
                return writer->write(doc);
            });
            if (!walked)
            {
                return std::unexpected(walked.error());
            }
            if (auto r = writer->end_section(); !r)
            {
                return std::unexpected(r.error());
            }
            manifest.search.push_back(std::move(out));
        }

        if (auto r = writer->finish(manifest_to_json(manifest)); !r)
        {
            return std::unexpected(r.error());
        }
        return manifest;
    }

    std::expected<ExportManifest, Error> read_export_manifest(const std::filesystem::path& source)
    {
        std::error_code ec;
        if (!std::filesystem::exists(source, ec))
        {
            return std::unexpected(invalid("no export at " + utf8_string(source)));
        }
        if (export_is_single_file(source))
        {
            // The manifest is the LAST non-empty line.
            std::ifstream in(source, std::ios::binary);
            if (!in)
            {
                return std::unexpected(invalid("could not read " + utf8_string(source)));
            }
            std::string line;
            std::string last;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (!line.empty())
                {
                    last = std::move(line);
                }
            }
            const std::string where = utf8_string(source);
            auto j = parse_line(last, where + " (last line)");
            if (!j || !j->is_object() || !j->contains("manifest"))
            {
                return std::unexpected(invalid(where + ": incomplete export -- its last line is not the manifest (the export did not finish)"));
            }
            return manifest_from_json((*j)["manifest"], where);
        }
        const auto path = source / "manifest.json";
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return std::unexpected(invalid(utf8_string(source) + ": incomplete export -- no manifest.json (the export did not finish)"));
        }
        std::stringstream text;
        text << in.rdbuf();
        Json j = Json::parse(text.str(), nullptr, false);
        if (j.is_discarded())
        {
            return std::unexpected(invalid(utf8_string(path) + ": not JSON"));
        }
        return manifest_from_json(j, utf8_string(path));
    }

    std::expected<void, Error> check_export_schema_version(const ExportManifest& manifest)
    {
        if (manifest.schema_version == kSchemaVersion)
        {
            return {};
        }
        const std::string have = std::to_string(manifest.schema_version);
        const std::string mine = std::to_string(kSchemaVersion);
        if (manifest.schema_version < kSchemaVersion)
        {
            return std::unexpected(Error{
                .code = kImportSchemaVersionMismatch,
                .message = "schema version mismatch: the export was written at schema version " + have + ", OLDER than this Kaarne (schema version " +
                           mine + "); an import needs the same version on both sides -- open the source database once with this Kaarne (it migrates to " +
                           mine + "), export it again, then import that export; nothing was imported"});
        }
        return std::unexpected(Error{
            .code = kImportSchemaVersionMismatch,
            .message = "schema version mismatch: the export was written at schema version " + have + ", NEWER than this Kaarne (schema version " + mine +
                       "); import it with a Kaarne at schema version " + have + "; nothing was imported"});
    }

    std::expected<ImportResult, Error> import_database(Database& db, const std::filesystem::path& source, const ImportOptions& options)
    {
        auto manifest = read_export_manifest(source);
        if (!manifest)
        {
            return std::unexpected(manifest.error());
        }
        if (auto r = check_export_schema_version(*manifest); !r)
        {
            return std::unexpected(r.error());
        }
        ImportResult result{.manifest = *manifest};

        // ---- the target: a Kaarne schema at this version, empty (or replace) ----
        if (auto r = db.apply_session_settings(); !r)
        {
            return std::unexpected(r.error());
        }
        auto has_schema = meta_table(db);
        if (!has_schema)
        {
            return std::unexpected(has_schema.error());
        }
        if (has_schema->has_value())
        {
            auto version = schema_version(db);
            if (!version)
            {
                return std::unexpected(version.error());
            }
            if (*version != kSchemaVersion)
            {
                return std::unexpected(Error{.code = kImportSchemaVersionMismatch,
                                             .message = "schema version mismatch: the target database is at schema version " + std::to_string(*version) +
                                                        " and this Kaarne at " + std::to_string(kSchemaVersion) +
                                                        "; import only into a database at the same version (or a new, empty one); nothing was imported"});
            }
            auto fresh = fresh_schema_counts();
            if (!fresh)
            {
                return std::unexpected(fresh.error());
            }
            auto target = read_catalog(db);
            if (!target)
            {
                return std::unexpected(target.error());
            }
            std::vector<std::string> holding;
            std::int64_t extra = 0;
            for (const auto& t : target->tables)
            {
                auto n = count_rows(db, t.name);
                if (!n)
                {
                    return std::unexpected(n.error());
                }
                const auto seed = fresh->contains(t.name) ? fresh->at(t.name) : 0;
                if (*n != seed)
                {
                    holding.push_back(t.name + "=" + std::to_string(*n));
                    extra += *n > seed ? *n - seed : 0;
                }
            }
            if (!holding.empty())
            {
                if (!options.replace)
                {
                    return std::unexpected(Error{
                        .code = kImportTargetNotEmpty,
                        .message = "the target database is not empty (" + std::to_string(holding.size()) +
                                   " table(s) differ from a fresh schema: " + mismatch_list(holding) +
                                   "); import refuses a non-empty target -- pass --replace to delete every row in it first (stop the Kaarne daemon that uses it before importing); nothing was imported"});
                }
                result.replaced = true;
            }
        }
        else
        {
            // No Kaarne schema: nothing else may live there either (a SQLite file / Postgres schema of someone else's).
            auto names = table_names(db);
            if (!names)
            {
                return std::unexpected(names.error());
            }
            for (const auto& n : *names)
            {
                if (!n.starts_with("sqlite_"))
                {
                    return std::unexpected(Error{.code = kImportTargetNotEmpty,
                                                 .message = "the target holds table \"" + n +
                                                            "\" but no Kaarne schema; import only into a Kaarne database or an empty one; nothing was imported"});
                }
            }
            if (auto r = ensure_schema(db); !r)
            {
                return std::unexpected(r.error());
            }
            result.created_schema = true;
        }

        auto catalog = read_catalog(db);
        if (!catalog)
        {
            return std::unexpected(catalog.error());
        }

        // ---- the target's tables and columns must be the export's ----
        std::map<std::string, const TableInfo*> target_tables;
        for (const auto& t : catalog->tables)
        {
            target_tables.emplace(t.name, &t);
        }
        std::vector<std::string> differences;
        std::set<std::string> exported;
        for (const auto& t : manifest->tables)
        {
            exported.insert(t.name);
            const auto it = target_tables.find(t.name);
            if (it == target_tables.end())
            {
                differences.push_back(t.name + " (not in the target)");
                continue;
            }
            std::set<std::string> want(t.columns.begin(), t.columns.end());
            std::set<std::string> have;
            for (const auto& c : it->second->columns)
            {
                have.insert(c.name);
            }
            if (want != have || want.size() != t.columns.size())
            {
                differences.push_back(t.name + " (columns differ)");
            }
        }
        for (const auto& [name, _] : target_tables)
        {
            if (!exported.contains(name))
            {
                differences.push_back(name + " (not in the export)");
            }
        }
        if (!differences.empty())
        {
            return std::unexpected(Error{.code = kImportSchemaMismatch,
                                         .message = "the export's tables do not match the target schema: " + mismatch_list(differences) +
                                                    "; nothing was imported"});
        }

        // ---- one transaction: wipe, load, rebuild search, re-check ----
        auto txn = Transaction::begin(db);
        if (!txn)
        {
            return std::unexpected(txn.error());
        }
        std::vector<PgForeignKey> foreign_keys;
        if (db.dialect() == Dialect::Sqlite)
        {
            // Checked at COMMIT instead of per row: a self reference or the question <-> question_proposal cycle
            // loads in any order. Reset by SQLite at the end of the transaction.
            if (auto r = db.execute("PRAGMA defer_foreign_keys = ON;"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else
        {
            // Postgres foreign keys are not deferrable: dropped for the load, re-added (and so re-validated over
            // every row) before COMMIT -- all inside this transaction (Postgres DDL is transactional).
            auto fks = pg_foreign_keys(db);
            if (!fks)
            {
                return std::unexpected(fks.error());
            }
            foreign_keys = std::move(*fks);
            for (const auto& fk : foreign_keys)
            {
                if (auto r = db.execute("ALTER TABLE " + quote_ident(fk.table) + " DROP CONSTRAINT " + quote_ident(fk.name) + ";"); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        // The work-change counter's triggers would move the counter row under every row
        // wiped and loaded, and the load must reproduce the export exactly, that row included. Dropped for the load
        // and re-installed before COMMIT, inside this transaction (DDL is transactional on both backends): no other
        // connection ever writes while they are missing. WorkChangeCounter.hpp.
        if (auto r = drop_work_change_triggers(db); !r)
        {
            return std::unexpected(r.error());
        }

        for (auto it = manifest->tables.rbegin(); it != manifest->tables.rend(); ++it)
        {
            if (auto r = db.execute("DELETE FROM " + quote_ident(it->name) + ";"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        SearchIndex& engine = search_index(db);
        for (const SearchCorpus corpus : kSearchCorpora)
        {
            if (auto r = engine.clear_documents(db, corpus); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::map<std::string, TableLoader> tables;
        for (const auto& t : manifest->tables)
        {
            TableLoader& loader = tables[t.name];
            loader.table = &t;
            const TableInfo& target = *target_tables.at(t.name);
            for (const auto& column : t.columns)
            {
                const auto c = std::find_if(target.columns.begin(), target.columns.end(), [&](const ColumnInfo& x) { return x.name == column; });
                loader.blob.push_back(c != target.columns.end() && kind_of_declared_type(c->type) == ValueKind::Blob);
            }
        }
        std::map<std::string, CorpusLoader> corpora;
        for (const auto& c : manifest->search)
        {
            corpora[c.corpus].corpus = *parse_search_corpus(c.corpus);
        }

        auto loaded = visit_sections(source, *manifest, [&](std::string_view kind, std::string_view name, const Json& value) -> std::expected<void, Error> {
            const std::string where = std::string(kind) + " " + std::string(name);
            if (kind == "search")
            {
                const auto it = corpora.find(std::string(name));
                if (it == corpora.end())
                {
                    return std::unexpected(invalid(where + ": a corpus the manifest does not list"));
                }
                return load_document(db, it->second, value, where);
            }
            const auto it = tables.find(std::string(name));
            if (it == tables.end())
            {
                return std::unexpected(invalid(where + ": a table the manifest does not list"));
            }
            TableLoader& loader = it->second;
            const ExportTable& t = *loader.table;
            if (!value.is_object() || value.size() != t.columns.size())
            {
                return std::unexpected(invalid(where + ": a row that does not carry exactly the manifest's " + std::to_string(t.columns.size()) + " columns"));
            }
            if (!loader.insert)
            {
                std::string cols;
                std::string marks;
                for (const auto& c : t.columns)
                {
                    cols += (cols.empty() ? "" : ", ") + quote_ident(c);
                    marks += marks.empty() ? "?" : ", ?";
                }
                auto stmt = Statement::create(db, "INSERT INTO " + quote_ident(t.name) + " (" + cols + ") VALUES (" + marks + ")");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                loader.insert.emplace(std::move(*stmt));
            }
            Statement& insert = *loader.insert;
            if (auto r = insert.reset(); !r)
            {
                return r;
            }
            for (std::size_t i = 0; i < t.columns.size(); ++i)
            {
                if (!value.contains(t.columns[i]))
                {
                    return std::unexpected(invalid(where + ": a row without column " + t.columns[i]));
                }
                if (auto r = bind_value(insert, static_cast<int>(i + 1), value[t.columns[i]], where + "." + t.columns[i], loader.blob[i]); !r)
                {
                    return r;
                }
            }
            if (auto r = insert.step(); !r)
            {
                return std::unexpected(Error{.code = r.error().code,
                                             .message = "loading " + where + " row " + std::to_string(loader.loaded + 1) + ": " + r.error().message});
            }
            ++loader.loaded;
            return {};
        });
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        for (auto& [_, loader] : corpora)
        {
            if (auto r = flush_file_lines(db, loader); !r)
            {
                return std::unexpected(r.error());
            }
        }

        // What the export held must be what the manifest said.
        std::vector<std::string> count_errors;
        for (const auto& [name, loader] : tables)
        {
            if (loader.loaded != loader.table->rows)
            {
                count_errors.push_back(name + ": manifest " + std::to_string(loader.table->rows) + ", export file " + std::to_string(loader.loaded));
            }
        }
        for (const auto& c : manifest->search)
        {
            const auto& loader = corpora.at(c.corpus);
            if (loader.loaded != c.documents)
            {
                count_errors.push_back("search " + c.corpus + ": manifest " + std::to_string(c.documents) + ", export file " + std::to_string(loader.loaded));
            }
        }
        if (!count_errors.empty())
        {
            return std::unexpected(Error{.code = kImportCountMismatch,
                                         .message = "row count mismatch between the manifest and the export's rows (" + mismatch_list(count_errors) +
                                                    "); the import was rolled back, nothing was imported"});
        }

        if (db.dialect() == Dialect::Sqlite)
        {
            auto violations = query_rows<3>(db, "SELECT * FROM pragma_foreign_key_check()");
            if (!violations)
            {
                return std::unexpected(violations.error());
            }
            if (!violations->empty())
            {
                std::vector<std::string> items;
                for (const auto& v : *violations)
                {
                    items.push_back(v[0] + " rowid " + v[1] + " -> " + v[2]);
                }
                return std::unexpected(Error{.code = kImportSchemaMismatch,
                                             .message = "the imported rows break foreign keys (" + mismatch_list(items) +
                                                        "); the import was rolled back, nothing was imported"});
            }
        }
        else
        {
            for (const auto& fk : foreign_keys)
            {
                if (auto r = db.execute("ALTER TABLE " + quote_ident(fk.table) + " ADD CONSTRAINT " + quote_ident(fk.name) + " " + fk.definition + ";"); !r)
                {
                    return std::unexpected(Error{.code = r.error().code,
                                                 .message = "foreign key " + fk.name + " on " + fk.table + " does not hold for the imported rows: " +
                                                            r.error().message + "; the import was rolled back, nothing was imported"});
                }
            }
            auto identities = pg_identity_columns(db);
            if (!identities)
            {
                return std::unexpected(identities.error());
            }
            for (const auto& [table, column] : *identities)
            {
                if (!tables.contains(table))
                {
                    continue; // an engine table: filled by defaults only
                }
                if (auto r = reseed_identity(db, table, column); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        // The counter's triggers back, never its row: that is the export's.
        if (auto r = install_work_change_triggers(db); !r)
        {
            return std::unexpected(r.error());
        }

        // The target now holds exactly the manifest's counts, or nothing is committed.
        for (const auto& t : manifest->tables)
        {
            auto n = count_rows(db, t.name);
            if (!n)
            {
                return std::unexpected(n.error());
            }
            if (*n != t.rows)
            {
                count_errors.push_back(t.name + ": manifest " + std::to_string(t.rows) + ", target " + std::to_string(*n));
            }
        }
        for (const auto& c : manifest->search)
        {
            auto n = engine.count_documents(db, *parse_search_corpus(c.corpus));
            if (!n)
            {
                return std::unexpected(n.error());
            }
            if (*n != c.documents)
            {
                count_errors.push_back("search " + c.corpus + ": manifest " + std::to_string(c.documents) + ", target " + std::to_string(*n));
            }
        }
        if (!count_errors.empty())
        {
            return std::unexpected(Error{.code = kImportCountMismatch,
                                         .message = "row count mismatch after the import (" + mismatch_list(count_errors) +
                                                    "); the import was rolled back, nothing was imported"});
        }

        if (auto r = txn->commit(); !r)
        {
            return std::unexpected(Error{.code = r.error().code, .message = "commit failed (a deferred foreign key?): " + r.error().message});
        }
        return result;
    }
} // namespace kaarne::Storage
