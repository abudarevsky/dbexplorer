#pragma once

#include <string>
#include <string_view>
#include <utility>

#include "dbexplorer/database/database.hpp"

namespace dbexplorer::database {

// Which feature currently owns the write transaction on a connection.
//
// A connection can only carry one transaction, so every feature that mutates
// data must declare which kind of session it is. Ownership makes it possible to
// reject interleaved SQL scripts, imports and grid edits instead of letting one
// feature commit or discard another one's pending work.
enum class SessionOwner {
  None,
  GridEdit,
  SqlScript,
  CsvImport,
  // A read-only export that needs a consistent snapshot.
  Export,
};

[[nodiscard]] std::string_view owner_name(SessionOwner owner) noexcept;

// One owner-scoped top level transaction.
//
// `begin()` opens a transaction only when the connection has none, and refuses
// when a different owner already holds one. Destruction never throws: a session
// that is still active is rolled back on a best effort basis, so an unexpected
// exit path can never leak an exception from a destructor.
class TransactionSession {
 public:
  explicit TransactionSession(Database& database) : database_(database) {}
  TransactionSession(const TransactionSession&) = delete;
  TransactionSession& operator=(const TransactionSession&) = delete;
  TransactionSession(TransactionSession&& other) noexcept
      : database_(other.database_), owner_(std::exchange(other.owner_, SessionOwner::None)),
        active_(std::exchange(other.active_, false)) {}
  ~TransactionSession() { discard(); }

  // Opens a transaction if the connection has none. Throws DatabaseError when
  // another owner already holds the transaction, or when BEGIN fails.
  //
  // `read_only` starts a deferred transaction, which is what a feature that only
  // reads (an export) needs: it gets a consistent snapshot without taking the
  // write lock away from other connections.
  void begin(SessionOwner owner, bool read_only = false);
  // Already running and owned by this session: safe to call repeatedly.
  void require_open() const;

  // True while this session believes it owns an open transaction.
  [[nodiscard]] bool active() const noexcept { return active_; }
  [[nodiscard]] SessionOwner owner() const noexcept { return owner_; }
  // True while the connection itself reports an open transaction.
  [[nodiscard]] bool connection_in_transaction() const noexcept;

  // Commits the transaction. Throws DatabaseError on failure; when the backend
  // has already rolled the transaction back (constraint failures do that), the
  // session forgets its ownership so the pending counters stay truthful.
  void commit();
  // Rolls the transaction back and reports backend failures. Does nothing when
  // this session does not own an open transaction.
  void rollback();
  // Best effort rollback used by destructors and error paths; never throws.
  // A session that never opened a transaction never touches the connection.
  void discard() noexcept;
  // Drops ownership without touching the connection (after a successful
  // commit/rollback or when the transaction ended by itself).
  void forget() noexcept {
    active_ = false;
    owner_ = SessionOwner::None;
  }

 private:
  Database& database_;
  SessionOwner owner_ = SessionOwner::None;
  bool active_ = false;
};

// A named savepoint inside an open transaction.
//
// Individual mutations run inside a savepoint so that a failure can undo just
// that mutation while earlier pending edits survive. Unless `release()` is
// called, the destructor rolls back to the savepoint and releases it, ignoring
// any error on the way out.
class SavepointScope {
 public:
  // Generates a unique, safe savepoint name and opens the savepoint. Throws
  // DatabaseError when it cannot be created.
  SavepointScope(Database& database, std::string_view label);
  SavepointScope(const SavepointScope&) = delete;
  SavepointScope& operator=(const SavepointScope&) = delete;
  ~SavepointScope();

  // Keeps the changes: releases the savepoint into the enclosing transaction.
  void release();
  // Undoes the changes but keeps the savepoint open (so the scope can decide
  // later, e.g. when reporting the error).
  void cancel() noexcept;
  // Name used for diagnostics in error messages.
  [[nodiscard]] const std::string& name() const noexcept { return name_; }

 private:
  void close_and_release() noexcept;

  Database& database_;
  std::string name_;
  bool released_ = false;
  bool cancelled_ = false;
};

}  // namespace dbexplorer::database
