#include "dbexplorer/services/export_service.hpp"

#include "dbexplorer/services/csv_record.hpp"
#include "dbexplorer/services/export_options.hpp"

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/transaction.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/database/row_cursor.hpp"

namespace dbexplorer::services {

std::vector<std::string> parse_csv_line(std::string_view line) {
  // One parser for the whole project: the record reader defines what a field
  // is, so this convenience wrapper cannot drift from it.
  std::istringstream input{std::string{line}};
  CsvRecordReader reader{input};
  CsvRecord record;
  if (!reader.next(record)) return {};
  return std::move(record.fields);
}

namespace {

// Quotes a CSV field when it contains a comma, quote, newline or CR.
std::string csv_field(const std::string& value, bool is_null) {
  if (is_null) return {};
  const bool needs_quotes =
      value.find_first_of(",\"\n\r") != std::string::npos;
  if (!needs_quotes) return value;
  std::string out = "\"";
  for (const char c : value) {
    // An embedded quote becomes a doubled quote; the character itself is not
    // appended again.
    if (c == '"') {
      out += "\"\"";
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}



}  // namespace

namespace {

// Shortest representation that reads back as the same double.
std::string format_double(double value) {
  if (!std::isfinite(value)) return value == value ? (value > 0 ? "inf" : "-inf") : "nan";
  char buffer[64] = {};
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string{buffer, static_cast<std::size_t>(result.ptr - buffer)};
}

std::string to_hex(const std::vector<std::uint8_t>& blob) {
  static const char* kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(blob.size() * 2);
  for (const std::uint8_t byte : blob) {
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0x0F]);
  }
  return out;
}

// The CSV cell form, following the fidelity rules documented on the API:
// NULL and empty text are both empty fields, BLOBs become the SQLite literal
// `x'<hex>'`, REALs round-trip exactly.
std::string csv_cell(const database::SqlValue& value) {
  switch (value.type()) {
    case database::SqlType::Null:
      return {};
    case database::SqlType::Integer:
      return std::to_string(std::get<std::int64_t>(value.storage()));
    case database::SqlType::Real:
      return format_double(std::get<double>(value.storage()));
    case database::SqlType::Blob:
      return "x'" + to_hex(value.as_blob()) + "'";
    case database::SqlType::Text:
      break;
  }
  return std::get<std::string>(value.storage());
}

}  // namespace

namespace {

// Writes through a temporary sibling and only then moves the file into place, so
// a write, flush or close failure cannot destroy or half-write the target.
class AtomicOutput {
 public:
  explicit AtomicOutput(std::filesystem::path target) : target_(std::move(target)) {}
  AtomicOutput(const AtomicOutput&) = delete;
  AtomicOutput& operator=(const AtomicOutput&) = delete;
  ~AtomicOutput() {
    if (!committed_) remove_temporary();
  }

  // Returns false and sets `message` when the target could not be prepared.
  bool open(std::string& message) {
    std::error_code code;
    const auto parent = target_.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, code);
    temporary_ = target_;
    temporary_ += ".dbexplorer-tmp-" + std::to_string(pid()) + "-" + std::to_string(counter());
    stream_ = std::make_unique<std::ofstream>(temporary_, std::ios::binary | std::ios::trunc);
    if (!stream_->is_open()) {
      message = "Cannot open " + temporary_.string() + " for writing";
      return false;
    }
    return true;
  }

  // Writes and flushes, reporting the stream state instead of assuming success.
  bool write(const std::string& text, std::string& message) {
    if (text.empty()) return true;
    if (!stream_->write(text.data(), static_cast<std::streamsize>(text.size()))) {
      message = "Writing " + temporary_.filename().string() + " failed";
      return false;
    }
    stream_->flush();
    if (!stream_->good()) {
      message = "Flushing " + temporary_.filename().string() + " failed";
      return false;
    }
    return true;
  }

  // Flushes, closes and then replaces the destination in one step.
  bool finish(std::string& message) {
    stream_->flush();
    stream_->close();
    if (!stream_->good()) {
      message = "Closing " + temporary_.filename().string() + " failed";
      return false;
    }
    stream_.reset();
    std::error_code code;
    std::filesystem::rename(temporary_, target_, code);
    if (code) {
      message = "Replacing " + target_.filename().string() + " failed: " + code.message();
      remove_temporary();
      return false;
    }
    committed_ = true;
    return true;
  }

 private:
  static unsigned counter() {
    static std::atomic<unsigned> value{0};
    return ++value;
  }

  static unsigned long long pid() {
    return static_cast<unsigned long long>(::getpid());
  }

  void remove_temporary() {
    if (temporary_.empty()) return;
    std::error_code code;
    std::filesystem::remove(temporary_, code);
    temporary_.clear();
  }

  std::filesystem::path target_;
  std::filesystem::path temporary_;
  std::unique_ptr<std::ofstream> stream_;
  bool committed_ = false;
};

}  // namespace

TransferResult ExportService::write_csv(const services::PageResult& page,
                                        const std::filesystem::path& target,
                                        const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    result.warnings.push_back(check.reason);
    return result;
  }

  std::string message;
  AtomicOutput output{target};
  if (!output.open(message)) {
    result.warnings.push_back(message);
    return result;
  }

  std::string text;
  for (std::size_t column = 0; column < page.columns.size(); ++column) {
    if (column > 0) text += ',';
    text += csv_field(page.columns[column].name, false);
  }
  text += '\n';
  for (const auto& row : page.rows) {
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      if (column > 0) text += ',';
      text += column < row.size() ? csv_field(csv_cell(row[column]), false) : std::string{};
    }
    text += '\n';
  }
  if (!output.write(text, message) || !output.finish(message)) {
    result.warnings.push_back(message);
    return result;
  }
  result.rows = page.rows.size();
  return result;
}

TransferResult ExportService::write_json(const services::PageResult& page,
                                         const std::filesystem::path& target,
                                         const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    result.warnings.push_back(check.reason);
    return result;
  }

  // A JSON object cannot hold two keys of the same name. Collapsing them would
  // silently drop a column, so the lossy format is refused instead.
  for (std::size_t i = 0; i < page.columns.size(); ++i) {
    for (std::size_t j = i + 1; j < page.columns.size(); ++j) {
      if (page.columns[i].name == page.columns[j].name) {
        result.warnings.push_back("Column '" + page.columns[i].name +
                                  "' appears more than once; JSON export cannot keep "
                                  "both, use CSV instead");
        return result;
      }
    }
  }

  nlohmann::json document = nlohmann::json::array();
  for (const auto& row : page.rows) {
    nlohmann::json record = nlohmann::json::object();
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      const database::SqlValue value =
          column < row.size() ? row[column] : database::SqlValue{};
      const std::string& name = page.columns[column].name;
      switch (value.type()) {
        case database::SqlType::Null:
          record[name] = nullptr;
          break;
        case database::SqlType::Integer:
          record[name] = std::get<std::int64_t>(value.storage());
          break;
        case database::SqlType::Real:
          // Parsed from the shortest round-trip text so the double survives.
          record[name] = nlohmann::json::parse(format_double(std::get<double>(value.storage())));
          break;
        case database::SqlType::Text:
          record[name] = std::get<std::string>(value.storage());
          break;
        case database::SqlType::Blob:
          // Binary is not valid JSON text. The hex object below is documented
          // and reversible, unlike a "<BLOB n bytes>" placeholder.
          record[name] = {{"$dbexplorer_blob_hex", to_hex(value.as_blob())}};
          break;
      }
    }
    document.push_back(std::move(record));
  }

  std::string message;
  AtomicOutput output{target};
  if (!output.open(message)) {
    result.warnings.push_back(message);
    return result;
  }
  if (!output.write(document.dump(2) + "\n", message) || !output.finish(message)) {
    result.warnings.push_back(message);
    return result;
  }
  result.rows = page.rows.size();
  return result;
}

TransferResult ExportService::table_to_csv(const std::string& table,
                                           const std::filesystem::path& target,
                                           long long max_rows,
                                           const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    result.warnings.push_back(check.reason);
    return result;
  }

  // One snapshot for the whole export: the scan runs inside a read transaction,
  // so a concurrent writer cannot make the file show a table that never existed.
  database::TransactionSession session{database_};
  try {
    session.begin(database::SessionOwner::Export, /*read_only=*/true);
  } catch (const database::DatabaseError& error) {
    result.warnings.push_back(error.what());
    return result;
  }

  std::string message;
  AtomicOutput output{target};
  if (!output.open(message)) {
    session.discard();
    result.warnings.push_back(message);
    return result;
  }

  // The column list and one scan, not a COUNT(*) and a schema lookup per chunk.
  std::unique_ptr<database::RowCursor> cursor;
  try {
    cursor = database_.scan("SELECT * FROM " + SchemaService::quote_identifier(table));
  } catch (const database::DatabaseError& error) {
    session.discard();
    result.warnings.push_back(error.what());
    return result;
  }

  std::string text;
  for (std::size_t column = 0; column < cursor->columns().size(); ++column) {
    if (column > 0) text += ',';
    text += csv_field(cursor->columns()[column].name, false);
  }
  text += '\n';

  long long written = 0;
  std::vector<database::SqlValue> row;
  while (max_rows <= 0 || written < max_rows) {
    if (options.cancellation != nullptr && options.cancellation->cancelled()) {
      // The file keeps what was written and the transaction is closed, so the
      // result describes a truncated export rather than a complete one.
      session.commit();
      result.rows = static_cast<std::size_t>(written);
      result.cancelled = true;
      result.warnings.push_back("Export cancelled after " + std::to_string(written) +
                                " row(s): the file is incomplete");
      return result;
    }
    bool ok = false;
    try {
      ok = cursor->next(row);
    } catch (const database::DatabaseError& error) {
      session.discard();
      result.warnings.push_back(error.what());
      return result;
    }
    if (!ok) break;
    for (std::size_t column = 0; column < cursor->columns().size(); ++column) {
      if (column > 0) text += ',';
      text += column < row.size() ? csv_field(csv_cell(row[column]), false) : std::string{};
    }
    text += '\n';
    ++written;
    // Bounded by batch size: nothing accumulates beyond the current buffer.
    if (text.size() >= 64 * 1024) {
      if (!output.write(text, message)) {
        session.discard();
        result.warnings.push_back(message);
        return result;
      }
      text.clear();
    }
  }

  if (!output.write(text, message) || !output.finish(message)) {
    session.discard();
    result.warnings.push_back(message);
    return result;
  }
  session.commit();
  result.rows = static_cast<std::size_t>(written);
  return result;
}

TransferResult ExportService::csv_to_table(const std::string& table,
                                           const std::filesystem::path& source,
                                           const CsvImportOptions& options) const {
  TransferResult result;
  result.path = source;

  std::ifstream input(source, std::ios::binary);
  if (!input.is_open()) {
    // No SQLite result code: this is a filesystem failure, not a database one.
    throw database::DatabaseError("Cannot open " + source.string());
  }

  const auto schema = SchemaService{database_}.describe_table(table);
  CsvReadOptions read_options;
  read_options.max_record_bytes = options.max_record_bytes;
  read_options.max_field_bytes = options.max_field_bytes;
  CsvRecordReader reader{input, read_options};

  // --- header -------------------------------------------------------------
  CsvRecord header;
  try {
    if (!reader.next(header)) {
      throw database::DatabaseError("The CSV file " + source.string() + " is empty");
    }
  } catch (const CsvError& error) {
    throw database::DatabaseError(std::string{"CSV header: "} + error.what());
  }

  // Source position -> destination column. Keeping the mapping explicit is what
  // stops a missing column from shifting every later value left.
  std::vector<std::size_t> targets;
  std::vector<std::string> names;
  targets.reserve(header.fields.size());
  names.reserve(header.fields.size());
  for (std::size_t index = 0; index < header.fields.size(); ++index) {
    const std::string& name = header.fields[index];
    if (name.empty()) {
      throw database::DatabaseError("CSV header column " + std::to_string(index + 1) +
                                    " has no name");
    }
    std::size_t match = schema.columns.size();
    for (std::size_t column = 0; column < schema.columns.size(); ++column) {
      if (schema.columns[column].name == name) {
        match = column;
        break;
      }
    }
    if (match == schema.columns.size()) {
      if (options.allow_missing_columns) continue;
      throw database::DatabaseError("CSV column '" + name + "' (position " +
                                    std::to_string(index + 1) +
                                    ") does not exist in " + table);
    }
    for (const std::size_t existing : targets) {
      if (existing == match) {
        throw database::DatabaseError("CSV column '" + name +
                                      "' appears more than once in the header");
      }
    }
    targets.push_back(match);
    names.push_back(name);
  }
  if (targets.empty()) {
    throw database::DatabaseError("No CSV column matches a column of " + table);
  }

  std::string sql = "INSERT INTO " + SchemaService::quote_identifier(table) + " (";
  for (std::size_t i = 0; i < targets.size(); ++i) {
    if (i > 0) sql += ", ";
    sql += SchemaService::quote_identifier(schema.columns[targets[i]].name);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < targets.size(); ++i) sql += i == 0 ? "?1" : ", ?" + std::to_string(i + 1);
  sql += ")";

  // --- rows ---------------------------------------------------------------
  // The import owns its transaction; a grid edit transaction that is already
  // open makes `begin` throw instead of joining someone else's work. Every
  // failure below leaves the destructor to roll the whole file back, so a
  // rejected import can never commit a subset.
  database::TransactionSession session{database_};
  session.begin(database::SessionOwner::CsvImport);

  try {
    CsvRecord row;
    while (reader.next(row)) {
      if (options.cancellation != nullptr && options.cancellation->cancelled()) {
        session.rollback();
        result.cancelled = true;
        result.warnings.push_back("Import cancelled after " +
                                  std::to_string(result.rows_attempted) +
                                  " record(s): nothing was committed");
        return result;
      }
      if (row.fields.size() != targets.size()) {
        throw database::DatabaseError(
            "Record " + std::to_string(row.start_line) + " has " +
            std::to_string(row.fields.size()) + " field(s) but the header names " +
            std::to_string(targets.size()) + "; the file is not imported");
      }
      std::vector<database::SqlValue> params;
      params.reserve(targets.size());
      for (std::size_t i = 0; i < targets.size(); ++i) {
        const std::string& text = row.fields[i];
        if (text.empty() && options.empty_field == CsvImportOptions::EmptyField::AsNull) {
          params.push_back(database::SqlValue{});
          continue;
        }
        // Always text: SQLite applies the declared affinity of the column, so
        // "007", "1-2" and integers beyond int64 keep their exact spelling in
        // TEXT columns instead of being mangled on the way in.
        params.push_back(database::SqlValue{text});
      }
      try {
        database_.execute(sql, params);
      } catch (const database::DatabaseError& error) {
        throw database::DatabaseError("Record " + std::to_string(row.start_line) +
                                          ": " + error.what() +
                                          "; the file is not imported",
                                      error.error_code());
      }
      ++result.rows_attempted;
    }
  } catch (const CsvError& error) {
    session.rollback();
    result.warnings.push_back(error.what());
    return result;
  } catch (const database::DatabaseError& error) {
    session.rollback();
    result.warnings.push_back(error.what());
    return result;
  }

  // The stream must have ended cleanly: a truncated file is a failure, not EOF.
  if (input.bad()) {
    session.rollback();
    result.warnings.push_back("Reading " + source.string() + " failed");
    return result;
  }

  try {
    session.commit();
  } catch (const database::DatabaseError& error) {
    result.warnings.push_back(error.what());
    return result;
  }
  // Only a committed import counts as imported rows.
  result.rows = result.rows_attempted;
  return result;
}

}  // namespace dbexplorer::services
