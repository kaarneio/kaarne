// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Statement.hpp"

#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/SqlTokens.hpp"

#include <string>
#include <utility>

// Statement is a facade over the
// driver's StatementImpl. The sqlite3_* calls that lived here (bind/step/
// column/reset, and their error texts) moved verbatim into SqliteDriver.cpp.

namespace kaarne::Storage
{
    namespace
    {
        // A moved-from Statement has no StatementImpl. The raw-pointer era
        // handed a null sqlite3_stmt* to sqlite3 (MISUSE from bind/step,
        // OK from reset, zero/empty from the column getters); the facade
        // keeps those answers instead of dereferencing null.
        [[nodiscard]] Error moved_from(std::string_view what)
        {
            return Error{.code = 21 /* SQLITE_MISUSE's value; no driver header here */,
                         .message = std::string(what) + ": Statement has no prepared statement (moved-from)"};
        }
    } // namespace

    std::expected<Statement, Error> Statement::create(const Database& db, std::string_view sql)
    {
        // The prepare()-time token expander (SqlTokens.hpp). SQL with
        // no '{' -- nearly all of it -- goes to the driver untouched, without
        // a copy; with one, recognised tokens expand for the dialect and
        // everything else is kept byte for byte.
        auto impl = sql.find('{') == std::string_view::npos ? db.connection().prepare(sql)
                                                            : db.connection().prepare(expand_sql_tokens(db.dialect(), sql));
        if (!impl)
        {
            return std::unexpected(impl.error());
        }
        return Statement(std::move(*impl));
    }

    Statement::Statement(std::unique_ptr<StatementImpl> impl) : impl_(std::move(impl))
    {
    }

    Statement::~Statement() = default;

    Statement::Statement(Statement&& other) noexcept = default;

    Statement& Statement::operator=(Statement&& other) noexcept = default;

    std::expected<void, Error> Statement::bind(int index, std::string_view value)
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::bind"));
        }
        return impl_->bind_text(index, value);
    }

    std::expected<void, Error> Statement::bind(int index, std::int64_t value)
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::bind"));
        }
        return impl_->bind_int64(index, value);
    }

    std::expected<void, Error> Statement::bind(int index, double value)
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::bind"));
        }
        return impl_->bind_double(index, value);
    }

    std::expected<void, Error> Statement::bind_blob(int index, std::string_view bytes)
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::bind_blob"));
        }
        return impl_->bind_blob(index, bytes);
    }

    std::expected<void, Error> Statement::bind_null(int index)
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::bind_null"));
        }
        return impl_->bind_null(index);
    }

    std::expected<bool, Error> Statement::step()
    {
        if (impl_ == nullptr)
        {
            return std::unexpected(moved_from("Statement::step"));
        }
        return impl_->step();
    }

    std::string Statement::column_text(int index) const
    {
        return impl_ != nullptr ? impl_->column_text(index) : std::string{};
    }

    std::int64_t Statement::column_int64(int index) const
    {
        return impl_ != nullptr ? impl_->column_int64(index) : 0;
    }

    double Statement::column_double(int index) const
    {
        return impl_ != nullptr ? impl_->column_double(index) : 0.0;
    }

    std::string Statement::column_blob(int index) const
    {
        return impl_ != nullptr ? impl_->column_blob(index) : std::string{};
    }

    bool Statement::column_is_null(int index) const
    {
        return impl_ != nullptr ? impl_->column_is_null(index) : true;
    }

    std::expected<void, Error> Statement::reset()
    {
        return impl_ != nullptr ? impl_->reset() : std::expected<void, Error>{};
    }
} // namespace kaarne::Storage
