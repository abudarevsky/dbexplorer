#include "dbexplorer/services/sql_statements.hpp"

namespace dbexplorer::services {

std::string trim_whitespace(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' ||
                         text[begin] == '\r')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\n' || text[end - 1] == '\r')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::vector<std::string> split_sql_statements(std::string_view sql) {
  std::vector<std::string> statements;
  std::string current;
  current.reserve(sql.size());

  char quote = '\0';       // active string/identifier quote, if any
  bool in_line_comment = false;
  bool in_block_comment = false;

  for (std::size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    const char next = i + 1 < sql.size() ? sql[i + 1] : '\0';

    if (in_line_comment) {
      current += c;
      if (c == '\n') in_line_comment = false;
      continue;
    }
    if (in_block_comment) {
      current += c;
      if (c == '*' && next == '/') {
        current += next;
        ++i;
        in_block_comment = false;
      }
      continue;
    }
    if (quote != '\0') {
      current += c;
      // Doubled quotes ('' or "") are escaped quotes, not the end of the literal.
      if (c == quote) {
        if (next == quote) {
          current += next;
          ++i;
        } else {
          quote = '\0';
        }
      }
      continue;
    }

    if (c == '-' && next == '-') {
      in_line_comment = true;
      current += c;
      continue;
    }
    if (c == '/' && next == '*') {
      in_block_comment = true;
      current += c;
      continue;
    }
    if (c == '\'' || c == '"' || c == '`' || c == '[') {
      quote = c;
      current += c;
      continue;
    }
    if (c == ';') {
      const std::string trimmed = trim_whitespace(current);
      if (!trimmed.empty()) statements.push_back(trimmed);
      current.clear();
      continue;
    }
    current += c;
  }

  const std::string trailing = trim_whitespace(current);
  if (!trailing.empty()) statements.push_back(trailing);
  return statements;
}

}  // namespace dbexplorer::services
