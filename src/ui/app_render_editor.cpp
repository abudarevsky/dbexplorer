// The SQL editor pane and the results pane below it.
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "app_internal.hpp"

namespace dbexplorer::ui {


ftxui::Element App::render_editor() const {
  // --- editor pane ---------------------------------------------------------
  const auto lines = split_lines(sql_buffer_.text());
  const std::size_t cursor_line_index = cursor_line();
  const std::size_t cursor_column_index = cursor_column();

  const int editor_height = std::max(4, term_height_ / 3);
  int first_line = 0;
  if (static_cast<int>(cursor_line_index) >= editor_height) {
    first_line = static_cast<int>(cursor_line_index) - editor_height + 1;
  }

  Elements editor_lines;
  for (std::size_t i = first_line; i < lines.size() && editor_lines.size() <
                                                   static_cast<std::size_t>(editor_height); ++i) {
    Element line;
    if (i == cursor_line_index) {
      const std::string text = lines[i];
      // The cursor column counts characters; convert it to a byte offset that
      // lands on a UTF-8 boundary so multibyte text is not cut in half.
      std::size_t byte_offset = 0;
      std::size_t counted = 0;
      while (counted < cursor_column_index && byte_offset < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[byte_offset]);
        std::size_t sequence = 1;
        if ((lead & 0xE0) == 0xC0) sequence = 2;
        else if ((lead & 0xF0) == 0xE0) sequence = 3;
        else if ((lead & 0xF8) == 0xF0) sequence = 4;
        if (byte_offset + sequence > text.size()) break;
        byte_offset += sequence;
        ++counted;
      }
      const std::size_t column = byte_offset;
      // One code point, not four bytes: four bytes is four characters in ASCII
      // and the first two bytes of a CJK glyph, which the highlight would then
      // cut in half and leave the rest of the line starting mid-character.
      const std::size_t character_end =
          std::min(text.size(), column + table_layout::code_point_length(text, column));
      Element before = ftxui::text(text.substr(0, column));
      Element cursor_cell = column >= text.size()
                                ? ftxui::text(" ")
                                : ftxui::text(text.substr(column, character_end - column));
      Element after = ftxui::text(text.substr(character_end));
      line = ftxui::hbox({before, cursor_cell | ftxui::bgcolor(ftxui::Color::Cyan) | ftxui::bold,
                          after});
    } else {
      line = ftxui::text(lines[i]);
    }
    editor_lines.push_back(line);
  }
  for (std::size_t i = editor_lines.size();
       i < static_cast<std::size_t>(editor_height); ++i) {
    editor_lines.push_back(ftxui::text(""));
  }

  Element editor_pane = ftxui::vbox({
                            ftxui::text(" SQL editor  (" + std::to_string(lines.size()) +
                                        " lines)   Ctrl+E execute | F8 history | Esc back ") |
                                ftxui::bold | ftxui::color(ftxui::Color::Yellow),
                            ftxui::separatorLight(),
                            ftxui::vbox(std::move(editor_lines)) | ftxui::flex,
                        }) |
                        ftxui::borderLight | ftxui::size(ftxui::HEIGHT, ftxui::EQUAL,
                                                         editor_height + 2);

  // --- results pane --------------------------------------------------------
  Element results;
  if (!query_executed_) {
    results = ftxui::vbox({
                  ftxui::text(" Results ") | ftxui::bold,
                  ftxui::separatorLight(),
                  ftxui::vbox({ftxui::text(" Press Ctrl+E to run the statement above ")}) |
                      ftxui::flex,
              }) |
              ftxui::borderLight;
  } else {
    std::string title = " Results (" + std::to_string(query_result_.total_rows) +
                        (query_result_.total_rows == 1 ? " row, " : " rows, ") +
                        format_milliseconds(query_elapsed_ms_) + " ms)";
    if (query_changes_ > 0 && query_result_.total_rows == 0) {
      title = " Results (" + std::to_string(query_changes_) + " rows changed, " +
              format_milliseconds(query_elapsed_ms_) + " ms)";
    }
    if (!query_truncation_notice_.empty()) {
      title += "  [truncated]";
    }
    results = render_grid(query_result_, title, query_selected_row_, query_selected_column_,
                          std::nullopt, services::SortDirection::Ascending,
                          query_pane_focused_, query_column_offset_);
  }

  Elements panes;
  panes.push_back(editor_pane);
  // A single statement needs no report; a script does.
  if (query_statements_.size() > 1) panes.push_back(render_statement_report());
  if (!query_errors_.empty()) {
    Elements errors;
    for (const std::string& error : query_errors_) {
      errors.push_back(ftxui::text(" " + error) | ftxui::color(ftxui::Color::RedLight));
    }
    panes.push_back(ftxui::vbox(std::move(errors)) | ftxui::borderLight |
                    ftxui::size(ftxui::HEIGHT, ftxui::EQUAL,
                                static_cast<int>(query_errors_.size()) + 2));
  }
  panes.push_back(results);
  return ftxui::vbox(std::move(panes)) | ftxui::flex;
}


}  // namespace dbexplorer::ui
