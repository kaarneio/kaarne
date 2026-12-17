// SPDX-License-Identifier: AGPL-3.0-or-later
// The admin-principal precondition's production
// probe (Dispatcher.hpp probe_admin_principal). Read-only use of the
// principal store: it never creates, migrates or writes the database.

#include "kaarne/Cli/Dispatcher.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <filesystem>
#include <system_error>

namespace kaarne::Cli
{
    AdminPrincipalStatus probe_admin_principal()
    {
        // The same path AdminCli.cpp's open_admin_database resolves, so the
        // check looks at exactly the database the command would open.
        const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;

        std::error_code ec;
        const bool exists = std::filesystem::exists(path_from_utf8(database_path), ec);
        if (ec)
        {
            return {AdminPrincipalStatus::State::unknown, "cannot stat \"" + database_path + "\": " + ec.message()};
        }
        if (!exists)
        {
            // No database yet: nobody can be an admin of it. Nothing is created.
            return {AdminPrincipalStatus::State::absent, database_path};
        }

        auto db = Storage::Database::open_read_only(database_path);
        if (!db)
        {
            return {AdminPrincipalStatus::State::unknown, "cannot open \"" + database_path + "\" read-only: " + db.error().message};
        }
        const auto admins = Storage::count_active_admins(*db);
        if (!admins)
        {
            return {AdminPrincipalStatus::State::unknown, "cannot count admin principals in \"" + database_path + "\": " + admins.error().message};
        }
        return {*admins > 0 ? AdminPrincipalStatus::State::present : AdminPrincipalStatus::State::absent, database_path};
    }
} // namespace kaarne::Cli
