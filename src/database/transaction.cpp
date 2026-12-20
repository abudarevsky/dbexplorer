#include "dbexplorer/database/transaction.hpp"

#include <cctype>
#include <atomic>
#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::database {

namespace {

// Savepoint names are generated, never taken from user input, but they are
// validated anyway so a bad label cannot produce invalid SQL.
std::string make_savepoint_name(std::string_view label) {
  static std::atomic<unsigned long> counter{0};
  std::string base = label.empty() ? std::string{"sp"} : std::string{label};
  for (char& c : base) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') c = '_';
  }
  if (base.empty()) base = "sp";
  return "dbex_" + base + "_" + std::to_string(counter.fetch_add(1));
}

}  // namespace

std::string_view owner_name(SessionOwner owner) noexcept {
  switch (owner) {
    case SessionOwner::None:
      return "none";
    case SessionOwner::GridEdit:
      return "grid edit";
    case SessionOwner::SqlScript:
      return "sql script";
    case SessionOwner::CsvImport:
      return "csv import";
    case SessionOwner::Export:
      return "export";
  }
  return "unknown";
}

void TransactionSession::begin(SessionOwner owner, bool read_only) {
  if (active_) {
    if (owner_ == owner) return;
    throw DatabaseError(std::string{"A transaction is already open and owned by the "} +
                        std::string{owner_name(owner_)} +
                        " session; finish it before starting a " + std::string{owner_name(owner)} +
                        " transaction");
  }
  if (connection_in_transaction()) {
    throw DatabaseError("The connection already has an open transaction that is not owned by "
                        "any dbexplorer session; resolve it before editing data");
  }
  if (read_only) {
    database_.execute("BEGIN DEFERRED");
  } else {
    database_.begin_transaction();
  }
  owner_ = owner;
  active_ = true;
}

void TransactionSession::require_open() const {
  if (!active_) {
    throw DatabaseError("No transaction is open");
  }
}

bool TransactionSession::connection_in_transaction() const noexcept {
  try {
    return database_.in_transaction();
  } catch (...) {
    return false;
  }
}

void TransactionSession::commit() {
  if (!active_) return;
  try {
    database_.commit_transaction();
    forget();
  } catch (const DatabaseError&) {
    // A failed COMMIT usually rolls the transaction back itself (deferred
    // foreign keys, constraint violations). Trust the connection, not the flag.
    if (!connection_in_transaction()) forget();
    throw;
  }
}

void TransactionSession::rollback() {
  if (!active_) {
    // A session that never opened a transaction must not touch one that belongs
    // to another owner; that work is not ours to discard.
    return;
  }
  try {
    database_.rollback_transaction();
  } catch (...) {
    forget();
    throw;
  }
  forget();
}

void TransactionSession::discard() noexcept {
  // Only the owning session may roll a transaction back.
  if (!active_) {
    forget();
    return;
  }
  if (connection_in_transaction()) {
    try {
      database_.rollback_transaction();
    } catch (...) {
      // Nothing actionable left: the connection is going away anyway.
    }
  }
  forget();
}

SavepointScope::SavepointScope(Database& database, std::string_view label)
    : database_(database), name_(make_savepoint_name(label)) {
  database_.execute("SAVEPOINT " + name_);
}

void SavepointScope::release() {
  if (released_) return;
  released_ = true;
  database_.execute("RELEASE " + name_);
}

void SavepointScope::cancel() noexcept {
  if (released_) return;
  cancelled_ = true;
  try {
    database_.execute("ROLLBACK TO " + name_);
  } catch (...) {
  }
}

void SavepointScope::close_and_release() noexcept {
  if (released_) return;
  try {
    if (!cancelled_) database_.execute("ROLLBACK TO " + name_);
    database_.execute("RELEASE " + name_);
  } catch (...) {
  }
}

SavepointScope::~SavepointScope() { close_and_release(); }

}  // namespace dbexplorer::database
