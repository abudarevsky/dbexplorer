#include "dbexplorer/services/export_service.hpp"

#include "dbexplorer/services/csv_record.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/transaction.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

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

std::string csv_value(const database::SqlValue& value) {
  if (value.type() == database::SqlType::Null) return csv_field({}, true);
  return csv_field(value.to_display_string(), false);
}

std::filesystem::path parent_of(const std::filesystem::path& target) {
  return target.has_parent_path() ? target.parent_path() : std::filesystem::path{""};
}

void ensure_parent(const std::filesystem::path& target) {
  const auto parent = parent_of(target);
  if (!parent.empty()) {
    std::error_code code;
    std::filesystem::create_directories(parent, code);
  }
}

}  // namespace

std::vector<std::string> parse_csv_line(std::string_view line) {
  // One parser for the whole project: the record reader defines what a field
  // is, so this convenience wrapper cannot drift from it.
  std::istringstream input{std::string{line}};
  CsvRecordReader reader{input};
  CsvRecord record;
  if (!reader.next(record)) return {};
  return std::move(record.fields);
}

TransferResult ExportService::write_csv(const services::PageResult& page,
                                        const std::filesystem::path& target) const {
  TransferResult result;
  result.path = target;

  ensure_parent(target);
  std::ofstream output(target);
  if (!output.is_open()) {
    result.warnings.push_back("Cannot open " + target.string() + " for writing");
    return result;
  }

  for (std::size_t column = 0; column < page.columns.size(); ++column) {
    output << (column == 0 ? std::string{} : ",")
           << csv_field(page.columns[column].name, false);
  }
  output << '\n';

  for (const auto& row : page.rows) {
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      output << (column == 0 ? std::string{} : ",")
             << (column < row.size() ? csv_value(row[column]) : std::string{});
    }
    output << '\n';
  }
  result.rows = page.rows.size();
  return result;
}

TransferResult ExportService::write_json(const services::PageResult& page,
                                         const std::filesystem::path& target) const {
  TransferResult result;
  result.path = target;

  nlohmann::json document = nlohmann::json::array();
  for (const auto& row : page.rows) {
    nlohmann::json record = nlohmann::json::object();
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      const database::SqlValue value =
          column < row.size() ? row[column] : database::SqlValue{};
      switch (value.type()) {
        case database::SqlType::Null:
          record[page.columns[column].name] = nullptr;
          break;
        case database::SqlType::Integer:
          record[page.columns[column].name] = value.as_integer().value_or(0);
          break;
        case database::SqlType::Real:
          record[page.columns[column].name] = value.as_real().value_or(0.0);
          break;
        case database::SqlType::Text:
          record[page.columns[column].name] = value.as_text().value_or(std::string{});
          break;
        case database::SqlType::Blob:
          // Blobs are not valid JSON text; keep them inspectable as hex.
          record[page.columns[column].name] = value.to_display_string();
          break;
      }
    }
    document.push_back(std::move(record));
  }

  ensure_parent(target);
  std::ofstream output(target);
  if (!output.is_open()) {
    result.warnings.push_back("Cannot open " + target.string() + " for writing");
    return result;
  }
  output << document.dump(2) << '\n';
  result.rows = page.rows.size();
  return result;
}

TransferResult ExportService::table_to_csv(const std::string& table,
                                           const std::filesystem::path& target,
                                           long long max_rows) const {
  TransferResult result;
  result.path = target;
  ensure_parent(target);
  std::ofstream output(target);
  if (!output.is_open()) {
    result.warnings.push_back("Cannot open " + target.string() + " for writing");
    return result;
  }

  long long written = 0;
  long long offset = 0;
  constexpr long long chunk = 500;
  bool header_written = false;
  while (max_rows <= 0 || written < max_rows) {
    services::PageRequest request;
    request.table = table;
    request.page = offset / chunk;
    request.page_size = chunk;
    services::PageResult page;
    try {
      page = TableDataService{database_}.fetch_page(request);
    } catch (const database::DatabaseError& error) {
      result.warnings.push_back(error.what());
      return result;
    }
    if (page.columns.empty()) {
      result.warnings.push_back("Table " + table + " is not readable");
      return result;
    }
    if (!header_written) {
      for (std::size_t column = 0; column < page.columns.size(); ++column) {
        output << (column == 0 ? std::string{} : ",")
               << csv_field(page.columns[column].name, false);
      }
      output << '\n';
      header_written = true;
    }
    for (const auto& row : page.rows) {
      if (max_rows > 0 && written >= max_rows) break;
      for (std::size_t column = 0; column < page.columns.size(); ++column) {
        output << (column == 0 ? std::string{} : ",")
               << (column < row.size() ? csv_value(row[column]) : std::string{});
      }
      output << '\n';
      ++written;
    }
    result.rows = static_cast<std::size_t>(written);
    if (static_cast<long long>(page.rows.size()) < chunk) break;
    offset += chunk;
  }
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
