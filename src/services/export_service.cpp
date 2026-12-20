#include "dbexplorer/services/export_service.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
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
  std::vector<std::string> fields;
  std::string field;
  bool quoted = false;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (quoted) {
      if (c == '"') {
        if (i + 1 < line.size() && line[i + 1] == '"') {
          field += '"';
          ++i;
        } else {
          quoted = false;
        }
      } else {
        field += c;
      }
      continue;
    }
    if (c == '"' && field.empty()) {
      quoted = true;
      continue;
    }
    if (c == ',') {
      fields.push_back(field);
      field.clear();
      continue;
    }
    if (c == '\r') continue;
    field += c;
  }
  fields.push_back(field);
  return fields;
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
                                           const std::filesystem::path& source) const {
  TransferResult result;
  result.path = source;

  std::ifstream input(source);
  if (!input.is_open()) {
    result.warnings.push_back("Cannot open " + source.string());
    return result;
  }

  std::string header;
  if (!std::getline(input, header)) {
    result.warnings.push_back("File is empty");
    return result;
  }
  const auto header_fields = parse_csv_line(header);

  // Map header names onto real table columns; unknown columns are reported.
  const auto schema = SchemaService{database_}.describe_table(table);
  std::vector<std::size_t> targets;
  std::vector<std::string> names;
  for (const std::string& field : header_fields) {
    bool found = false;
    for (std::size_t column = 0; column < schema.columns.size(); ++column) {
      if (schema.columns[column].name == field) {
        targets.push_back(column);
        found = true;
        break;
      }
    }
    if (!found) {
      result.warnings.push_back("Column '" + field + "' does not exist in " + table);
    }
    names.push_back(field);
  }
  if (targets.empty()) {
    result.warnings.push_back("No CSV column matches a column of " + table);
    return result;
  }

  std::string sql = "INSERT INTO " + SchemaService::quote_identifier(table) + " (";
  for (std::size_t i = 0; i < targets.size(); ++i) {
    if (i > 0) sql += ", ";
    sql += SchemaService::quote_identifier(schema.columns[targets[i]].name);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < targets.size(); ++i) sql += i == 0 ? "?" : ", ?";
  sql += ")";

  // The import owns its transaction; a grid edit transaction that is already
  // open makes this throw instead of joining (and later committing) someone
  // else's work. Phase 8 replaces the row handling with an atomic, validated
  // import, but the ownership rule applies already.
  database::TransactionSession session{database_};
  session.begin(database::SessionOwner::CsvImport);

  std::string line;
  while (std::getline(input, line)) {
    if (line.empty()) continue;
    const auto fields = parse_csv_line(line);
    std::vector<database::SqlValue> params;
    params.reserve(targets.size());
    for (std::size_t i = 0; i < targets.size(); ++i) {
      const std::size_t index = i < fields.size() ? i : std::string::npos;
      const std::string text = index == std::string::npos ? std::string{} : fields[index];
      if (text.empty()) {
        params.push_back(database::SqlValue{});  // NULL
        continue;
      }
      // Numeric fields keep their SQLite type; everything else stays text so
      // that values like "007" or identifiers are not mangled.
      bool numeric = true;
      bool has_separator = false;
      for (std::size_t c = 0; c < text.size(); ++c) {
        const char ch = text[c];
        if (ch == '.' || ch == 'e' || ch == 'E' || ch == '+' || ch == '-') has_separator = true;
        else if (ch < '0' || ch > '9') { numeric = false; break; }
      }
      if (numeric && !text.empty() && text.find_first_not_of("0123456789") == std::string::npos) {
        long long value = 0;
        try {
          value = std::stoll(text);
        } catch (...) {
          value = 0;
        }
        params.push_back(database::SqlValue{value});
      } else if (numeric && has_separator) {
        try {
          params.push_back(database::SqlValue{std::stod(text)});
        } catch (...) {
          params.push_back(database::SqlValue{text});
        }
      } else {
        params.push_back(database::SqlValue{text});
      }
    }
    try {
      database_.execute(sql, params);
      ++result.rows;
    } catch (const database::DatabaseError& error) {
      result.warnings.push_back("Line " + std::to_string(result.rows + 1) + ": " + error.what());
    }
  }
  session.commit();
  return result;
}

}  // namespace dbexplorer::services
