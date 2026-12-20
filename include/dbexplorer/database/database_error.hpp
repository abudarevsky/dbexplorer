#pragma once

#include <stdexcept>
#include <string>

namespace dbexplorer::database {

// Exception type for every failure reported by a database backend.
// It carries the human readable message plus the backend specific error code
// (the SQLite result code) so the UI can present both.
class DatabaseError : public std::runtime_error {
 public:
  DatabaseError(std::string message, int error_code = 0);

  // Backend specific error code (SQLite extended result code).
  int error_code() const noexcept { return error_code_; }

  // Primary result code with the extension bits removed.
  [[nodiscard]] int primary_code() const noexcept;

  // Short human readable name for a SQLite result code. The extended code is
  // looked up first; unknown codes stay visible as SQLITE_CODE_<n>.
  [[nodiscard]] static std::string name_for(int error_code);

 private:
  int error_code_;
};

}  // namespace dbexplorer::database
