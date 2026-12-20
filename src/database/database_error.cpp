#include "dbexplorer/database/database_error.hpp"

#include <sqlite3.h>

#include <array>
#include <string>

namespace dbexplorer::database {

namespace {

// SQLite result codes, listed with the names the UI reports. The extended
// codes come first so a lookup can prefer the precise diagnosis.
// Both tables are plain name tables so a lookup never has to guess the size.
using NameTable = std::pair<int, const char*>;
constexpr std::array<NameTable, 23> kExtendedNames = {{
    {SQLITE_CONSTRAINT_CHECK, "SQLITE_CONSTRAINT_CHECK"},
    {SQLITE_CONSTRAINT_COMMITHOOK, "SQLITE_CONSTRAINT_COMMITHOOK"},
    {SQLITE_CONSTRAINT_FOREIGNKEY, "SQLITE_CONSTRAINT_FOREIGNKEY"},
    {SQLITE_CONSTRAINT_FUNCTION, "SQLITE_CONSTRAINT_FUNCTION"},
    {SQLITE_CONSTRAINT_NOTNULL, "SQLITE_CONSTRAINT_NOTNULL"},
    {SQLITE_CONSTRAINT_PRIMARYKEY, "SQLITE_CONSTRAINT_PRIMARYKEY"},
    {SQLITE_CONSTRAINT_TRIGGER, "SQLITE_CONSTRAINT_TRIGGER"},
    {SQLITE_CONSTRAINT_UNIQUE, "SQLITE_CONSTRAINT_UNIQUE"},
    {SQLITE_CONSTRAINT_VTAB, "SQLITE_CONSTRAINT_VTAB"},
    {SQLITE_CONSTRAINT_ROWID, "SQLITE_CONSTRAINT_ROWID"},
    {SQLITE_IOERR_READ, "SQLITE_IOERR_READ"},
    {SQLITE_IOERR_SHORT_READ, "SQLITE_IOERR_SHORT_READ"},
    {SQLITE_IOERR_WRITE, "SQLITE_IOERR_WRITE"},
    {SQLITE_IOERR_FSYNC, "SQLITE_IOERR_FSYNC"},
    {SQLITE_IOERR_LOCK, "SQLITE_IOERR_LOCK"},
    {SQLITE_BUSY_RECOVERY, "SQLITE_BUSY_RECOVERY"},
    {SQLITE_BUSY_SNAPSHOT, "SQLITE_BUSY_SNAPSHOT"},
    {SQLITE_LOCKED_SHAREDCACHE, "SQLITE_LOCKED_SHAREDCACHE"},
    {SQLITE_CANTOPEN_ISDIR, "SQLITE_CANTOPEN_ISDIR"},
    {SQLITE_CANTOPEN_FULLPATH, "SQLITE_CANTOPEN_FULLPATH"},
    {SQLITE_READONLY_DBMOVED, "SQLITE_READONLY_DBMOVED"},
    {SQLITE_READONLY_DIRECTORY, "SQLITE_READONLY_DIRECTORY"},
    {SQLITE_CORRUPT_VTAB, "SQLITE_CORRUPT_VTAB"},
}};

constexpr std::array<NameTable, 22> kPrimaryNames = {{
    {SQLITE_ERROR, "SQLITE_ERROR"},
    {SQLITE_INTERNAL, "SQLITE_INTERNAL"},
    {SQLITE_PERM, "SQLITE_PERM"},
    {SQLITE_ABORT, "SQLITE_ABORT"},
    {SQLITE_BUSY, "SQLITE_BUSY"},
    {SQLITE_LOCKED, "SQLITE_LOCKED"},
    {SQLITE_NOMEM, "SQLITE_NOMEM"},
    {SQLITE_READONLY, "SQLITE_READONLY"},
    {SQLITE_INTERRUPT, "SQLITE_INTERRUPT"},
    {SQLITE_IOERR, "SQLITE_IOERR"},
    {SQLITE_CORRUPT, "SQLITE_CORRUPT"},
    {SQLITE_NOTFOUND, "SQLITE_NOTFOUND"},
    {SQLITE_FULL, "SQLITE_FULL"},
    {SQLITE_CANTOPEN, "SQLITE_CANTOPEN"},
    {SQLITE_PROTOCOL, "SQLITE_PROTOCOL"},
    {SQLITE_EMPTY, "SQLITE_EMPTY"},
    {SQLITE_SCHEMA, "SQLITE_SCHEMA"},
    {SQLITE_TOOBIG, "SQLITE_TOOBIG"},
    {SQLITE_CONSTRAINT, "SQLITE_CONSTRAINT"},
    {SQLITE_MISMATCH, "SQLITE_MISMATCH"},
    {SQLITE_MISUSE, "SQLITE_MISUSE"},
    {SQLITE_ROW, "SQLITE_ROW"},
}};

template <std::size_t N>
const char* lookup(const std::array<NameTable, N>& table, int code) {
  for (const auto& entry : table) {
    if (entry.first == code) return entry.second;
  }
  return nullptr;
}

}  // namespace

DatabaseError::DatabaseError(std::string message, int error_code)
    : std::runtime_error(message), error_code_(error_code) {}

int DatabaseError::primary_code() const noexcept { return error_code_ & 0xFF; }

std::string DatabaseError::name_for(int error_code) {
  // Prefer the exact extended code: SQLITE_CONSTRAINT_FOREIGNKEY and friends
  // carry information the primary code alone does not.
  if (const char* extended = lookup(kExtendedNames, error_code)) return extended;

  const int primary = error_code & 0xFF;
  const char* name = lookup(kPrimaryNames, primary);
  if (name == nullptr) {
    // Unknown code: keep the numeric value visible instead of pretending it is
    // a plain SQLITE_ERROR.
    return "SQLITE_CODE_" + std::to_string(error_code);
  }
  if (error_code != primary) {
    // Report the actual code that was seen, not just its primary fallback.
    return std::string{name} + " (extended " + std::to_string(error_code) + ")";
  }
  return name;
}

}  // namespace dbexplorer::database
