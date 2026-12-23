#include "dbexplorer/database/database.hpp"

#include "dbexplorer/database/result_set.hpp"
#include "dbexplorer/database/sql_value.hpp"

#include <utility>

namespace dbexplorer::database {

Database::~Database() = default;
StatementActivityObserver::~StatementActivityObserver() = default;
Database::Database(Database&&) noexcept = default;
Database& Database::operator=(Database&&) noexcept = default;

void Database::begin_transaction() { execute("BEGIN IMMEDIATE"); }
void Database::commit_transaction() { execute("COMMIT"); }
void Database::rollback_transaction() { execute("ROLLBACK"); }

void Database::set_open(bool open) { is_open_ = open; }
void Database::set_path(std::filesystem::path path) { path_ = std::move(path); }
void Database::set_changes(long long changes) {
  if (changes_ != nullptr) *changes_ = changes;
}

}  // namespace dbexplorer::database
