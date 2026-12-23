// Shared internals of the App translation units.
//
// The frame geometry and the small text helpers used by more than one unit live
// here instead of in an anonymous namespace inside a single .cpp: the grid, the
// views, the editor pane and the overlays all have to agree on the same chrome
// widths and on the same cell-aware text fitting. Everything here is internal to
// the UI library; nothing under `include/` depends on it.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "dbexplorer/ui/table_layout.hpp"

namespace dbexplorer::ui {

// Terminal chrome the layout units share.
constexpr int kSidebarWidth = 30;
constexpr int kRowNumberWidth = 6;
// Columns kept visible around the selection while scrolling horizontally.
constexpr std::size_t kMinColumnWidth = 4;
constexpr std::size_t kMaxColumnWidth = 48;
// Terminal rows consumed by borders, the grid header, separators and the bar.
constexpr int kChromeHeight = 7;
constexpr int kHelpWidth = 60;
constexpr std::size_t kHistoryVisible = 12;

using ftxui::Element;
using ftxui::Elements;

// Truncates text to `width` UTF-8 characters and pads it so that every cell of
// a column occupies exactly the same width.
inline std::string fit_text(const std::string& text, std::size_t width, bool align_right) {
  // Widths are terminal cells, not bytes: CJK and emoji are two cells wide and
  // a combining mark is none, so counting characters would misalign every row.
  return table_layout::fit_to_cells(text, width, align_right);
}

inline std::string object_glyph(models::ObjectKind kind) {
  switch (kind) {
    case models::ObjectKind::Table:
      return "T";
    case models::ObjectKind::View:
      return "V";
    case models::ObjectKind::Index:
      return "i";
    case models::ObjectKind::Trigger:
      return "t";
  }
  return "?";
}

inline bool column_is_numeric(const std::string& declared_type) {
  if (declared_type.empty()) return false;
  static const std::vector<std::string> kTypes{"INT", "REAL", "FLOA", "DOUB", "NUM", "DEC"};
  std::string upper = declared_type;
  std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
  for (const std::string& type : kTypes) {
    if (upper.find(type) != std::string::npos) return true;
  }
  return false;
}

// Formats a duration with two decimals, without locale surprises.
inline std::string format_milliseconds(double milliseconds) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.2f", milliseconds);
  return buffer;
}

// Drops the "SQL <statement>: " prefix so that status lines stay readable.
inline std::string explain(const std::string& message) {
  const std::string prefix = "SQL ";
  if (message.rfind(prefix, 0) != 0) return message;
  const std::size_t separator = message.find(": ");
  if (separator == std::string::npos) return message;
  return message.substr(separator + 2);
}

inline std::string plural(std::size_t count, const std::string& singular) {
  return std::to_string(count) + " " + singular + (count == 1 ? "" : "s");
}

// Splits text into lines, preserving empty trailing lines.
inline std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> lines;
  std::string line;
  for (const char c : text) {
    if (c == '\n') {
      lines.push_back(line);
      line.clear();
    } else {
      line += c;
    }
  }
  lines.push_back(line);
  return lines;
}

// Wraps text into lines of at most `cells` cells each, cut on code point
// boundaries and measured in terminal cells (a wide glyph counts two and is
// never split). Existing newlines start a new line. A long value wrapped this
// way stays fully readable by scrolling: every part of it reaches the screen.
inline std::vector<std::string> wrap_to_cells(const std::string& text, std::size_t cells) {
  std::vector<std::string> lines;
  std::string current;
  std::size_t used = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    if (text[offset] == '\n') {
      lines.push_back(current);
      current.clear();
      used = 0;
      offset += 1;
      continue;
    }
    const std::size_t step = table_layout::code_point_length(text, offset);
    const std::size_t width = static_cast<std::size_t>(table_layout::cell_width_at(text, offset));
    if (!current.empty() && used + width > cells) {
      lines.push_back(current);
      current.clear();
      used = 0;
    }
    current.append(text, offset, step);
    used += width;
    offset += step;
  }
  lines.push_back(current);
  return lines;
}

}  // namespace