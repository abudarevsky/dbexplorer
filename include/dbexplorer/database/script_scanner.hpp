#pragma once

#include <memory>
#include <string>

namespace dbexplorer::database {

// Streams the statements of a SQL script, one at a time.
//
// Splitting a script up front means preparing every statement before any of them
// has run, which fails as soon as a statement depends on an earlier one
// ("CREATE TABLE u ...; INSERT INTO u ..." cannot be compiled before the CREATE
// runs). This scanner asks the backend parser for the next statement *when the
// caller wants it*, so the schema is always up to date.
//
// Boundary knowledge stays in the backend: trigger bodies, bracketed
// identifiers, comments and quoted semicolons are handled by SQLite's own
// parser, not by a heuristic here.
class ScriptScanner {
 public:
  ScriptScanner() = default;
  virtual ~ScriptScanner();
  ScriptScanner(const ScriptScanner&) = delete;
  ScriptScanner& operator=(const ScriptScanner&) = delete;

  // Reads the next statement, verbatim (its terminating semicolon and any
  // trailing comments included). Returns false when the script is exhausted or
  // when the remainder cannot be parsed; in the latter case `error()` explains.
  virtual bool next(std::string& statement) = 0;

  // Why the scanner stopped, empty while it is still making progress.
  [[nodiscard]] const std::string& error() const noexcept { return error_; }
  // Text the parser could not turn into a statement (an incomplete script).
  [[nodiscard]] const std::string& trailing() const noexcept { return trailing_; }

 protected:
  std::string error_;
  std::string trailing_;
};

}  // namespace dbexplorer::database
