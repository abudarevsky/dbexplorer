#include "dbexplorer/database/database_error.hpp"

#include <unordered_map>

namespace dbexplorer::database {

DatabaseError::DatabaseError(std::string message, int error_code)
    : std::runtime_error(message), error_code_(error_code) {}

std::string DatabaseError::name_for(int error_code) {
  // The subset of result codes the UI mentions explicitly; anything else is
  // reported as "SQLITE_ERROR" style generic text below.
  static const std::unordered_map<int, const char*> kNames = {
      {1, "SQLITE_ERROR"},        {3, "SQLITE_MISUSE"},
      {5, "SQLITE_NOMEM"},        {6, "SQLITE_INTERRUPT"},
      {8, "SQLITE_READONLY"},     {9, "SQLITE_IOERR"},
      {11, "SQLITE_CORRUPT"},     {12, "SQLITE_NOTFOUND"},
      {14, "SQLITE_FULL"},        {17, "SQLITE_CANTOPEN"},
      {18, "SQLITE_PROTOCOL"},    {19, "SQLITE_BUSY"},
      {20, "SQLITE_LOCKED"},      {21, "SQLITE_TOOBIG"},
      {25, "SQLITE_CONSTRAINT"},  {26, "SQLITE_MISMATCH"},
      {772, "SQLITE_CONSTRAINT_UNIQUE"},
      {1562, "SQLITE_CONSTRAINT_PRIMARYKEY"},
      {1819, "SQLITE_CONSTRAINT_FOREIGNKEY"},
      {1965, "SQLITE_CONSTRAINT_NOTNULL"},
  };
  if (const auto it = kNames.find(error_code & 0xFF); it != kNames.end()) {
    return it->second;
  }
  return "SQLITE_ERROR";
}

}  // namespace dbexplorer::database
