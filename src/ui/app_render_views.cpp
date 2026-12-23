// The whole-view panes: the browser page, the structure view, the database
// information panel and the full-value inspector. Like the grid unit these are
// const drawing functions over state loaded before the frame.
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "app_internal.hpp"

namespace dbexplorer::ui {


ftxui::Element App::render_database_info() const {
  auto row = [](const std::string& label, const std::string& value) {
    return ftxui::hbox({
        ftxui::text("  " + fit_text(label, 26, false)) | ftxui::color(ftxui::Color::Cyan),
        ftxui::text(value) | ftxui::bold,
    });
  };
  const auto& stats = database_stats_;
  auto bytes = [](std::uintmax_t size) {
    if (size < 1024) return std::to_string(size) + " B";
    if (size < 1024 * 1024) return std::to_string(size / 1024) + " KiB";
    return std::to_string(size / (1024 * 1024)) + " MiB";
  };

  Elements lines;
  lines.push_back(row("File", database_->path().string()));
  lines.push_back(row("Size", bytes(stats.file_size_bytes)));
  lines.push_back(row("Page size", std::to_string(stats.page_size) + " bytes"));
  lines.push_back(row("Pages", std::to_string(stats.page_count)));
  lines.push_back(row("Free pages", std::to_string(stats.freelist_count)));
  lines.push_back(ftxui::separatorLight());
  lines.push_back(row("Tables", std::to_string(stats.table_count)));
  lines.push_back(row("Views", std::to_string(stats.view_count)));
  lines.push_back(row("Indexes", std::to_string(stats.index_count)));
  lines.push_back(row("Triggers", std::to_string(stats.trigger_count)));
  lines.push_back(row("Foreign keys", std::to_string(stats.foreign_key_count)));
  lines.push_back(ftxui::separatorLight());
  // "not checked" is dim rather than red: it is not a fault, it is work nobody
  // asked for. A real problem is red.
  Element integrity = ftxui::text("  " + stats.integrity) | ftxui::bold;
  if (stats.integrity == "ok") {
    integrity = ftxui::text("  ok") | ftxui::bold | ftxui::color(ftxui::Color::Green);
  } else if (stats.integrity == "not checked") {
    integrity = ftxui::text("  not checked  (press i to check)") | ftxui::dim;
  } else {
    integrity = integrity | ftxui::color(ftxui::Color::RedLight);
  }
  lines.push_back(ftxui::hbox({
      ftxui::text("  Integrity") | ftxui::color(ftxui::Color::Cyan),
      integrity,
  }));
  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text("  ROWS PER TABLE ") | ftxui::bold);
  for (const auto& [table, rows] : stats.table_rows) {
    lines.push_back(ftxui::hbox({
        ftxui::text("  " + fit_text(table, 26, false)),
        ftxui::text(rows < 0 ? std::string{"not measured  (press c to count)"}
                             : std::to_string(rows)),
    }));
  }
  lines.push_back(ftxui::separatorLight());

  // A database with many tables makes this list longer than a short terminal is
  // tall, so the body scrolls and the hint line stays pinned: scrolling must not
  // hide the only place that names the keys.
  const int visible = std::max(1, term_height_ - 6);
  info_scroll_ = std::clamp(info_scroll_, 0, std::max(0, static_cast<int>(lines.size()) - 1));
  const int from = std::min(info_scroll_, std::max(0, static_cast<int>(lines.size()) - visible));
  Elements body;
  for (std::size_t i = static_cast<std::size_t>(from);
       i < lines.size() && static_cast<int>(static_cast<long long>(i) - from) < visible; ++i) {
    body.push_back(lines[i]);
  }
  Element footer =
      ftxui::text(" c count rows | i integrity check | F5 refresh | F9 / Esc back ") |
      ftxui::dim;

  Element panel = ftxui::vbox({
                      ftxui::text(" Database information ") | ftxui::bold,
                      ftxui::vbox(std::move(body)) | ftxui::flex,
                      footer,
                  }) |
                  ftxui::borderLight | ftxui::focus;
  return panel | ftxui::flex;
}


ftxui::Element App::render_inspector() const {
  // A long value (a BLOB description, a wide row) does not fit a short terminal.
  // It is wrapped at the box width and the pane scrolls, so every part of the
  // value reaches the screen instead of being cut off silently. The box is
  // `term_width_ - 10` wide with two borders and a leading space; the margin
  // keeps the wrap off the border.
  const std::size_t wrap_width = static_cast<std::size_t>(std::max(8, term_width_ - 13));
  const auto lines = wrap_to_cells(inspector_text_, wrap_width);
  const int visible = std::max(1, term_height_ - 5);
  inspector_scroll_ = std::clamp(inspector_scroll_, 0, std::max(0, static_cast<int>(lines.size()) - 1));
  const int from = std::min(inspector_scroll_, std::max(0, static_cast<int>(lines.size()) - visible));
  Elements body;
  for (std::size_t i = from; i < lines.size() && static_cast<int>(i) < from + visible; ++i) {
    body.push_back(ftxui::text(" " + lines[i]));
  }
  if (static_cast<int>(lines.size()) > visible) {
    body.push_back(ftxui::text(" " + std::to_string(from + 1) + "-" +
                               std::to_string(std::min<int>(lines.size(), from + visible)) +
                               " of " + std::to_string(lines.size()) + "  (Up/Down to scroll)") |
                  ftxui::dim);
  }
  ftxui::Element box = ftxui::vbox({
                           ftxui::text(" Full value ") | ftxui::bold |
                               ftxui::color(ftxui::Color::Yellow),
                           ftxui::separatorLight(),
                           ftxui::vbox(std::move(body)) | ftxui::flex,
                       }) |
                       ftxui::borderDouble | ftxui::size(ftxui::WIDTH, ftxui::EQUAL,
                                                         term_width_ - 10);
  return ftxui::dbox({ftxui::filler(), box, ftxui::filler()});
}


ftxui::Element App::render_browser() const {
  if (!object_definition_.empty()) {
    Elements lines;
    for (const std::string& line : split_lines(object_definition_)) {
      lines.push_back(ftxui::text(" " + line));
    }
    Element panel = ftxui::vbox({
                        ftxui::text(" Definition of " +
                                    (has_selection()
                                         ? objects_[static_cast<std::size_t>(selected_object_)].name
                                         : std::string{})) |
                            ftxui::bold,
                        ftxui::separatorLight(),
                        ftxui::vbox(std::move(lines)) | ftxui::flex,
                    }) |
                    ftxui::borderLight;
    if (active_panel_ == Panel::Data) panel = panel | ftxui::focus;
    return panel | ftxui::flex;
  }
  if (!has_selection()) {
    Element panel = ftxui::vbox({
                        ftxui::text(" This database has no tables yet "),
                        ftxui::text(" Press F2 to open the SQL editor and create one ") |
                            ftxui::dim,
                    }) |
                    ftxui::borderLight;
    if (active_panel_ == Panel::Data) panel = panel | ftxui::focus;
    return panel | ftxui::flex;
  }

  std::string title = " " + objects_[static_cast<std::size_t>(selected_object_)].name +
                      "  (" + std::to_string(page_.total_rows) + " rows)";
  if (!filter_applied_.empty()) title += "  [filtered]";
  return render_grid(page_, title, selected_row_, selected_column_, sort_column_,
                     sort_direction_, active_panel_ == Panel::Data, column_offset_, true);
}


ftxui::Element App::render_statement_report() const {
  Elements lines;
  std::size_t index = 1;
  for (const auto& statement : query_statements_) {
    // Only the first line of the statement: a multi-line script must not push
    // the results out of the frame.
    std::string label = statement.sql;
    const auto newline = label.find('\n');
    if (newline != std::string::npos) label.erase(newline);
    if (label.size() > 48) label = label.substr(0, 47) + "...";

    std::string detail;
    bool failed = false;
    if (statement.failed()) {
      detail = "failed";
      failed = true;
    } else if (statement.returned_rows) {
      detail = std::to_string(statement.rows) + " row(s)";
      if (statement.truncated) {
        // This statement's own cut. The pane marker describes the result on
        // screen, which may be a later statement's complete one.
        detail += ", " + std::to_string(statement.rows_dropped) + " more dropped";
      }
    } else if (statement.changes > 0) {
      detail = std::to_string(statement.changes) + " row(s) changed";
    } else {
      detail = "ok";
    }
    auto style = failed ? std::function<Element(Element)>(ftxui::color(ftxui::Color::RedLight))
                        : std::function<Element(Element)>(ftxui::dim);
    lines.push_back(ftxui::hbox({
                        ftxui::text(" " + std::to_string(index) + ". ") | ftxui::dim,
                        ftxui::text(label) | style,
                        ftxui::filler(),
                        ftxui::text(detail + " ") | style,
                    }));
    ++index;
  }
  if (lines.empty()) return ftxui::text("");

  ftxui::Element pane = ftxui::vbox({
                               ftxui::text(" Statements ") | ftxui::bold,
                               ftxui::separatorLight(),
                               ftxui::vbox(std::move(lines)) | ftxui::flex,
                           }) |
                        ftxui::borderLight;
  // Never take more room than the results pane needs.
  const int height = std::min<int>(static_cast<int>(query_statements_.size()) + 3,
                                   std::max(3, term_height_ / 3));
  return pane | ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, height);
}


ftxui::Element App::render_schema() const {
  if (!schema_loaded_) {
    Element panel = ftxui::vbox({ftxui::text(" No structure available ")}) | ftxui::borderLight;
    return panel | ftxui::flex;
  }

  Elements lines;
  lines.push_back(ftxui::text(" COLUMNS ") | ftxui::bold | ftxui::color(ftxui::Color::Cyan));
  lines.push_back(ftxui::text("    name                      type           flags"));

  for (const auto& column : table_schema_.columns) {
    std::string flags;
    if (column.primary_key) {
      flags += "PK" + (column.primary_key_position > 1
                           ? std::to_string(column.primary_key_position)
                           : std::string{});
    }
    if (column.not_null) flags += (flags.empty() ? std::string{} : ", ") + "NOT NULL";
    if (!column.default_value.empty()) {
      flags += (flags.empty() ? std::string{} : ", ") + "default " + column.default_value;
    }
    lines.push_back(ftxui::hbox({
        ftxui::text("    " + fit_text(column.name, 26, false)),
        ftxui::text(fit_text(column.declared_type, 14, false)) |
            ftxui::color(ftxui::Color::Yellow),
        ftxui::text(flags) | ftxui::color(ftxui::Color::Green),
    }));
  }

  if (!table_schema_.foreign_keys.empty()) {
    lines.push_back(ftxui::separatorLight());
    lines.push_back(ftxui::text(" FOREIGN KEYS ") | ftxui::bold | ftxui::color(ftxui::Color::Cyan));
    for (const auto& key : table_schema_.foreign_keys) {
      lines.push_back(ftxui::text("    " + key.column + " -> " + key.referenced_table + "." +
                                  key.referenced_column + "  (on delete " + key.on_delete + ")"));
    }
  }

  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text(" INDEXES ") | ftxui::bold | ftxui::color(ftxui::Color::Cyan));
  const auto& indexes = schema_cache_->indexes_for(table_schema_.name);
  if (indexes.empty()) {
    lines.push_back(ftxui::text("    none") | ftxui::dim);
  } else {
    for (const auto& index : indexes) {
      std::string columns;
      for (std::size_t i = 0; i < index.columns.size(); ++i) {
        columns += (i == 0 ? std::string{} : ", ") + index.columns[i];
      }
      lines.push_back(ftxui::text("    " + index.name + " (" + columns + ")" +
                                  (index.unique ? "  unique" : "")));
    }
  }

  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text(" TRIGGERS ") | ftxui::bold | ftxui::color(ftxui::Color::Cyan));
  const auto& triggers = schema_cache_->triggers_for(table_schema_.name);
  if (triggers.empty()) {
    lines.push_back(ftxui::text("    none") | ftxui::dim);
  } else {
    for (const auto& trigger : triggers) {
      lines.push_back(ftxui::text("    " + trigger.name + "  " + trigger.events));
    }
  }

  if (!table_schema_.sql.empty()) {
    lines.push_back(ftxui::separatorLight());
    lines.push_back(ftxui::text(" DEFINITION ") | ftxui::bold | ftxui::color(ftxui::Color::Cyan));
    for (const auto& definition_line : split_lines(table_schema_.sql)) {
      lines.push_back(ftxui::text("    " + definition_line) | ftxui::color(ftxui::Color::GrayLight));
    }
  }

  const int visible = std::max(1, term_height_ - kChromeHeight);
  schema_line_count_ = static_cast<int>(lines.size());
  schema_scroll_ = std::clamp(schema_scroll_, 0, std::max(0, schema_line_count_ - visible));
  Elements window(lines.begin() + schema_scroll_,
                  lines.begin() + schema_scroll_ +
                      std::min(visible, schema_line_count_ - schema_scroll_));

  Element panel = ftxui::vbox({
                      ftxui::text(" Structure of " + table_schema_.name) | ftxui::bold,
                      ftxui::separatorLight(),
                      ftxui::vbox(std::move(window)) | ftxui::flex,
                  }) |
                  ftxui::borderLight;
  return panel | ftxui::flex;
}


}  // namespace dbexplorer::ui
