// The overlays and the status bar: help, prompts, confirmation, export menu,
// history and the bottom line every frame ends with.
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "app_internal.hpp"

namespace dbexplorer::ui {


ftxui::Element App::render_history_overlay() const {
  const auto& entries = history_->entries();
  Elements lines;
  lines.push_back(ftxui::text(" Query history  (most recent last) ") | ftxui::bold |
                  ftxui::color(ftxui::Color::Yellow));
  lines.push_back(ftxui::separatorLight());

  // The durable history notice travels with the overlay: the status line can be
  // scrolled or covered, and a statement the user cannot save is worth seeing while
  // they are looking at the history itself.
  if (!history_notice_.empty()) {
    lines.push_back(ftxui::text(" ! " + history_notice_) | ftxui::color(ftxui::Color::Red));
    lines.push_back(ftxui::separatorLight());
  }

  if (entries.empty()) {
    lines.push_back(ftxui::text(" No queries recorded yet ") | ftxui::dim);
  } else {
    const int selected = std::clamp(history_selection_, 0, static_cast<int>(entries.size()) - 1);
    const int first = std::max(0, selected - static_cast<int>(kHistoryVisible) + 1);
    for (std::size_t i = static_cast<std::size_t>(first); i < entries.size(); ++i) {
      const auto& entry = entries[i];
      std::string label = entry.sql;
      if (label.size() > 70) label = label.substr(0, 67) + "...";
      const std::string first_line = label.find('\n') == std::string::npos
                                         ? label
                                         : label.substr(0, label.find('\n'));
      Element line = ftxui::text(" " + fit_text(entry.timestamp, 20, false) + " " + first_line);
      if (static_cast<int>(i) == selected) {
        line = line | ftxui::bold | ftxui::bgcolor(ftxui::Color::Blue) |
               ftxui::color(ftxui::Color::White);
      }
      lines.push_back(line);
    }
  }
  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text(" Enter load | Up/Down select | Esc close ") | ftxui::dim);

  Element box = ftxui::vbox(std::move(lines)) | ftxui::borderDouble |
                ftxui::size(ftxui::WIDTH, ftxui::EQUAL, term_width_ - 4);
  return ftxui::dbox({ftxui::filler(), box, ftxui::filler()});
}


ftxui::Element App::render_help() const {
  const auto row = [](const char* keys, const char* action) {
    return ftxui::hbox({
        ftxui::text(fit_text(keys, 18, false)) | ftxui::bold | ftxui::color(ftxui::Color::Cyan),
        ftxui::text(action) | ftxui::flex,
    });
  };

  Elements lines = {
      ftxui::text(" Keyboard shortcuts ") | ftxui::bold | ftxui::color(ftxui::Color::Yellow),
      ftxui::separatorLight(),
      row("F1", "Toggle this help"),
      row("F2", "SQL editor"),
      row("F3", "Table structure (schema) view"),
      row("F5", "Refresh structure and data"),
      row("F6", "Switch pane (structure/data, editor/results)"),
      row("F8", "Query history"),
      row("F10 / q", "Quit"),
      row("Ctrl+C", "Cancel the running operation; guarded quit when idle"),
      row("Esc", "Back or cancel"),
      row("Up / Down", "Move selection or scroll"),
      row("Left / Right", "Move between columns or cursor"),
      row("s", "Cycle sort on the selected column"),
      row("PgUp / PgDn", "Previous / next page"),
      row("Home / End", "First / last row of the page"),
      row("Ctrl+Up/Down", "First / last page"),
      row("Ctrl+Left/Right", "Scroll columns"),
      row("[ / ]", "Smaller / larger page size"),
      row("- / =", "Narrow / widen the selected column"),
      row("0 / *", "Natural width: this column / all columns"),
      row("Ctrl+F", "Filter rows by text"),
      row("F4", "Edit the selected cell"),
      row("n", "Insert a new row (NULL values)"),
      row("d / Del", "Delete the selected row"),
      row("Ctrl+S", "Commit pending changes"),
      row("Ctrl+Z", "Roll back pending changes"),
      row("F7", "Export the focused page or query result"),
      row("p", "Import a CSV file into the table"),
      row("F9", "Database information (counts and integrity are requested with c and i)"),
      row("c", "Count every table (info view)"),
      row("i", "Run PRAGMA integrity_check (info view)"),
      row("Enter", "Inspect the full value of a cell"),
      row("Ctrl+E / F6", "Run SQL, then move keys to the results"),
      row("Ctrl+T", "Show the query plan (SQL editor)"),
      row("Ctrl+E", "Execute the SQL editor buffer"),
      ftxui::separatorLight(),
      ftxui::text(" Press any key to close ") | ftxui::dim,
  };

  // The shortcut list is longer than a small terminal is tall, so it scrolls.
  const int visible = std::max(1, term_height_ - 5);
  help_scroll_ = std::clamp(help_scroll_, 0, std::max(0, static_cast<int>(lines.size()) - 1));
  const int from = std::min(help_scroll_, std::max(0, static_cast<int>(lines.size()) - visible));
  Elements window;
  for (std::size_t i = from; i < lines.size() && static_cast<int>(i) < from + visible; ++i) {
    window.push_back(lines[i]);
  }
  if (static_cast<int>(lines.size()) > visible) {
    window.push_back(ftxui::text(" Up/Down scroll (" + std::to_string(from + 1) + "-" +
                                 std::to_string(std::min<int>(lines.size(), from + visible)) +
                                 " of " + std::to_string(lines.size()) + ")") |
                     ftxui::dim);
  }

  Element box = ftxui::vbox(std::move(window)) | ftxui::borderDouble |
                ftxui::size(ftxui::WIDTH, ftxui::EQUAL, kHelpWidth);
  return ftxui::dbox({ftxui::filler(), box, ftxui::filler()});
}


ftxui::Element App::render_prompt() const {
  return ftxui::hbox({
             ftxui::text(" " + prompt_label_ + ": ") | ftxui::bold |
                 ftxui::color(ftxui::Color::Yellow),
             ftxui::text(prompt_buffer_.text()) | ftxui::bold,
             ftxui::filler(),
             ftxui::text(" Enter apply | Esc cancel ") | ftxui::dim,
         }) |
         ftxui::bgcolor(ftxui::Color::GrayDark);
}


ftxui::Element App::render_confirm() const {
  ftxui::Element box = ftxui::vbox({
                           ftxui::text(" " + confirm_message_) | ftxui::bold,
                           ftxui::text(" y = yes    n = no    ") | ftxui::dim,
                       }) |
                       ftxui::borderDouble | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, 62);
  return ftxui::dbox({ftxui::filler(), box, ftxui::filler()});
}


ftxui::Element App::render_export_menu() const {
  const std::vector<std::string> options = {
      "Export current page as CSV",
      "Export current page as JSON",
      "Export whole table as CSV",
  };
  Elements lines;
  lines.push_back(ftxui::text(" Export ") | ftxui::bold | ftxui::color(ftxui::Color::Yellow));
  lines.push_back(ftxui::separatorLight());
  for (std::size_t i = 0; i < options.size(); ++i) {
    Element line = ftxui::text(" " + options[i]);
    if (static_cast<int>(i) == export_selection_) {
      line = line | ftxui::bold | ftxui::bgcolor(ftxui::Color::Blue) |
             ftxui::color(ftxui::Color::White);
    }
    lines.push_back(line);
  }
  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text(" Enter select | Esc cancel ") | ftxui::dim);

  ftxui::Element box = ftxui::vbox(std::move(lines)) | ftxui::borderDouble |
                       ftxui::size(ftxui::WIDTH, ftxui::EQUAL, 40);
  return ftxui::dbox({ftxui::filler(), box, ftxui::filler()});
}


ftxui::Element App::render_filter_prompt() const {
  return ftxui::hbox({
             ftxui::text(" Filter: ") | ftxui::bold | ftxui::color(ftxui::Color::Yellow),
             ftxui::text(filter_buffer_.text()) | ftxui::bold,
             ftxui::filler(),
             ftxui::text(" Enter apply | Esc cancel ") | ftxui::dim,
         }) |
         ftxui::bgcolor(ftxui::Color::GrayDark);
}


ftxui::Element App::render_status_bar() const {
  // The busy state is visible at all times: while a worker runs an operation
  // the bar says so and names the one key that interrupts it.
  const std::string hints =
      background_busy()
          ? " busy: Ctrl+C cancels "
          : editor_ != nullptr && editor_->has_pending_changes()
                ? " Ctrl+S save | F1 help "
                : " F1 help | F10 quit ";
  return ftxui::hbox({
             ftxui::text(status_text()) | ftxui::color(ftxui::Color::Black) |
                 ftxui::bgcolor(ftxui::Color::GrayLight) | ftxui::flex,
             ftxui::text(hints) | ftxui::color(ftxui::Color::Black) |
                 ftxui::bgcolor(ftxui::Color::GrayLight),
         });
}


}  // namespace dbexplorer::ui
