#pragma once

#include <cstddef>
#include <istream>
#include <stdexcept>
#include <string>
#include <vector>

namespace dbexplorer::services {

// One logical CSV record. A record may span several physical lines when a
// quoted field contains a newline.
struct CsvRecord {
  std::vector<std::string> fields;
  // 1-based line the record starts on and the line it ends on.
  std::size_t start_line = 0;
  std::size_t end_line = 0;
};

// Failure while reading CSV input. Carries the record and field position so the
// user can find the problem in the source file.
class CsvError : public std::runtime_error {
 public:
  enum class Kind { Malformed, TooLarge, ReadFailure };

  CsvError(std::string message, Kind kind, std::size_t record, std::size_t column = 0);

  [[nodiscard]] Kind kind() const noexcept { return kind_; }
  [[nodiscard]] std::size_t record() const noexcept { return record_; }
  // 1-based field number, 0 when the position is not known.
  [[nodiscard]] std::size_t column() const noexcept { return column_; }

 private:
  Kind kind_;
  std::size_t record_;
  std::size_t column_;
};

// Limits that keep a hostile or corrupted file from exhausting memory.
struct CsvReadOptions {
  // Every byte consumed for one record counts, including delimiters, quote
  // characters and newlines inside a quoted field: a line of thousands of commas
  // is a hostile input even when its payload is tiny.
  std::size_t max_record_bytes = 8u * 1024u * 1024u;
  std::size_t max_field_bytes = 1u * 1024u * 1024u;
  // Bounds the field vector, so a delimiter-heavy line fails before the record
  // grows past what the caller is willing to hold.
  std::size_t max_fields = 1024u;
};

// Stream reader for RFC 4180 flavoured CSV:
//  - CRLF, LF and a lone CR all end a record,
//  - a quoted field may contain newlines, commas and doubled quotes,
//  - a final record without a trailing newline is returned,
//  - completely blank lines are skipped: a blank line is not a record, so
//    a single empty column must be exported quoted as an empty field,
//  - malformed quoting is reported instead of being guessed at.
class CsvRecordReader {
 public:
  explicit CsvRecordReader(std::istream& stream, CsvReadOptions options = {})
      : stream_(stream), options_(options) {}

  // Returns false at a clean end of input. Throws CsvError for malformed
  // quoting, oversized records/fields and stream read failures (a read failure
  // must never be mistaken for end of file).
  bool next(CsvRecord& out);

 private:
  std::istream& stream_;
  CsvReadOptions options_;
  // Line numbering is carried across calls: the reader is the only thing that
  // knows how many lines the records already consumed.
  std::size_t line_ = 1;
};

}  // namespace dbexplorer::services
