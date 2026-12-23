#include "dbexplorer/services/csv_record.hpp"

namespace dbexplorer::services {

namespace {
constexpr int kEof = std::char_traits<char>::eof();

bool is_line_end(int c) noexcept { return c == '\n' || c == '\r'; }
}  // namespace

CsvError::CsvError(std::string message, Kind kind, std::size_t record, std::size_t column)
    : std::runtime_error(std::move(message)), kind_(kind), record_(record), column_(column) {}

bool CsvRecordReader::next(CsvRecord& out) {
  // A stream that is already in a failed state must not look like end of file:
  // silently stopping there would import a truncated file without a word.
  if (stream_.bad()) {
    throw CsvError("Reading the CSV file failed", CsvError::Kind::ReadFailure, 0, 0);
  }
  out = CsvRecord{};

  enum class State { StartField, InQuoted, AfterQuote, InUnquoted };
  State state = State::StartField;
  std::size_t& line = line_;  // 1-based, and shared between records
  std::string field;
  std::size_t field_index = 0;  // number of fields already finished
  std::size_t record_bytes = 0;

  // The one bound check. Every accounting point below funnels through it, so
  // no consumed byte — and no record exit — can bypass the limits.
  auto check_size = [&]() {
    if (field.size() > options_.max_field_bytes) {
      throw CsvError("Field " + std::to_string(field_index + 1) + " of record " +
                         std::to_string(out.start_line) + " exceeds the allowed size of " +
                         std::to_string(options_.max_field_bytes) + " bytes",
                     CsvError::Kind::TooLarge, out.start_line, field_index + 1);
    }
    if (record_bytes > options_.max_record_bytes) {
      throw CsvError("Record " + std::to_string(out.start_line) + " exceeds the " +
                         "allowed size of " + std::to_string(options_.max_record_bytes) +
                         " bytes",
                     CsvError::Kind::TooLarge, out.start_line, field_index + 1);
    }
    if (field_index >= options_.max_fields) {
      throw CsvError("Record " + std::to_string(out.start_line) + " has more than " +
                         std::to_string(options_.max_fields) + " field(s)",
                     CsvError::Kind::TooLarge, out.start_line, field_index + 1);
    }
  };

  // The one accounting point: every consumed byte is charged here exactly once
  // and checked here. Delimiters, quote characters, CRLF and newlines inside a
  // quoted field are input bytes too. Payload bytes are charged by this same
  // call when they are consumed; appending them to the field never charges a
  // second time.
  auto take = [&]() {
    const int c = stream_.get();
    if (c != kEof) {
      ++record_bytes;
      check_size();
    }
    return c;
  };

  while (true) {
    // Fresh accounting for the upcoming line. A blank line is skipped, not
    // read as a record, so its bytes must not inherit — or trip — the previous
    // record's counters; the first byte of a real record is charged by the
    // take() below, which leaves record_bytes at exactly one.
    record_bytes = 0;
    field.clear();
    field_index = 0;

    int c = take();
    if (c == kEof) return false;
    // Treat CRLF as one line ending so a blank CRLF line is still blank.
    if (c == '\r' && stream_.peek() == '\n') {
      take();
      c = '\n';
    }
    if (c == '\n') {  // blank line: skipped, not an empty record
      ++line;
      continue;
    }

    // `line` already names the line the first character belongs to.
    out.start_line = line;
    out.end_line = line;
    auto end_line = [&](int ch) {
      if (ch == '\r' && stream_.peek() == '\n') take();
      out.end_line = line;
      ++line;
      if (stream_.bad()) {
        throw CsvError("Reading the CSV file failed", CsvError::Kind::ReadFailure,
                       out.start_line, field_index + 1);
      }
    };

    bool done = false;
    while (!done) {
      switch (state) {
        case State::StartField:
          if (c == '"') {
            // The opening quote is consumed here; `c` becomes the first byte of
            // the quoted field.
            c = take();
            state = State::InQuoted;
            break;
          }
          state = State::InUnquoted;
          [[fallthrough]];
        case State::InUnquoted:
          if (c == kEof) {  // end of input ends the record without a line end
            done = true;
            break;
          }
          if (c == ',') {
            out.fields.push_back(std::move(field));
            field.clear();
            ++field_index;
            // A delimiter is syntax, so it is charged and checked like any
            // other input byte; the take() below does both.
            c = take();
            state = State::StartField;
            break;
          }
          if (is_line_end(c)) {
            end_line(c);
            done = true;
            break;
          }
          if (c == '"') {
            throw CsvError("Record " + std::to_string(out.start_line) + ", field " +
                               std::to_string(field_index + 1) +
                               ": a quote character may only start a field",
                           CsvError::Kind::Malformed, out.start_line, field_index + 1);
          }
          field += static_cast<char>(c);
          c = take();
          break;
        case State::InQuoted:
          if (c == kEof) {
            throw CsvError("Record " + std::to_string(out.start_line) +
                               " ends inside a quoted field",
                           CsvError::Kind::Malformed, out.start_line, field_index + 1);
          }
          if (c == '"') {
            if (stream_.peek() == '"') {  // doubled quote: two input bytes
              field += '"';
              take();  // the second quote of the pair
              c = take();
              break;
            }
            c = take();
            state = State::AfterQuote;
            break;
          }
          if (c == '\n') ++line;  // newlines inside a quoted field
          field += static_cast<char>(c);
          c = take();
          break;
        case State::AfterQuote:
          if (c == ',') {
            out.fields.push_back(std::move(field));
            field.clear();
            ++field_index;
            c = take();
            state = State::StartField;
            break;
          }
          if (is_line_end(c)) {
            end_line(c);
            done = true;
            break;
          }
          if (c == kEof) {  // end of input right after a closing quote
            done = true;
            break;
          }
          throw CsvError("Record " + std::to_string(out.start_line) + ", field " +
                             std::to_string(field_index + 1) +
                             ": unexpected text after a closing quote",
                         CsvError::Kind::Malformed, out.start_line, field_index + 1);
      }
    }
    // The one record exit: every path above lands here, so the bounds are
    // checked even when the file ends mid-record — the last payload byte of an
    // unterminated field is accounted here — before the final field is moved
    // out and the string is no longer readable.
    check_size();
    out.fields.push_back(std::move(field));
    return true;
  }
}

}  // namespace dbexplorer::services
