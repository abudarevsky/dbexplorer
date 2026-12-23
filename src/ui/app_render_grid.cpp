// The grid: column planning, header and row drawing, and the object sidebar.
//
// Split out of `app.cpp` so the drawing code is a unit of its own: everything here
// is a const member function reading state that was loaded before the frame
// started, which is what makes a frame provable as query-free (see
// `tests/test_ui_render.cpp`).
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "app_internal.hpp"

namespace dbexplorer::ui {

// --- rendering -------------------------------------------------------------

std::vector<std::size_t> App::compute_column_widths(const services::PageResult& data) const {
  // Natural widths, in terminal cells. Fitting them into the terminal is the
  // planner's job, so this only measures what the data would like.
  std::vector<std::size_t> widths(data.columns.size(), kMinColumnWidth);
  for (std::size_t column = 0; column < data.columns.size(); ++column) {
    std::size_t width = table_layout::text_cells(data.columns[column].name);
    for (const auto& row : data.rows) {
      if (column >= row.size()) continue;
      width = std::max(width, table_layout::text_cells(row[column].to_display_string()));
    }
    widths[column] = std::clamp(width, kMinColumnWidth, kMaxColumnWidth);
  }
  return widths;
}

// Manual widths are keyed by table and column name, so two tables may share a
// column name without sharing a width, and a width never leaks into another
// table's page. The separator cannot occur in an identifier SQLite would accept
// unquoted, and quoted identifiers are compared as written.
std::string App::manual_width_key(const std::string& table, const std::string& column) {
  return table + "\x1f" + column;
}

// The widths the grid plans from: natural where nothing was set, manual where a
// key set one. Manual widths apply to the browser grid only -- the query results
// pane plans from the data it holds.
std::vector<std::size_t> App::planned_column_widths(const services::PageResult& data,
                                                    bool manual_widths) const {
  std::vector<std::size_t> widths = compute_column_widths(data);
  if (!manual_widths || !has_selection()) return widths;
  const std::string table = current_table();
  for (std::size_t i = 0; i < widths.size() && i < data.columns.size(); ++i) {
    const auto entry = manual_widths_.find(manual_width_key(table, data.columns[i].name));
    if (entry != manual_widths_.end()) widths[i] = entry->second;
  }
  return widths;
}

// Cells left for the grid body after the sidebar, the row-number gutter and the
// borders. The planner adds the column separators itself.
std::size_t App::grid_available_cells() const {
  int chrome = kRowNumberWidth + 4;
  if (view_ != View::Editor) chrome += kSidebarWidth + 2;
  const int available = term_width_ - chrome;
  return static_cast<std::size_t>(std::max(1, available));
}

// Plans which columns are visible for the grid or the query results.
table_layout::ColumnPlan App::grid_plan(const services::PageResult& data,
                                        int selected_column, int column_offset,
                                        bool manual_widths) const {
  const std::vector<std::size_t> natural = planned_column_widths(data, manual_widths);
  auto plan = table_layout::plan_columns(
      natural, grid_available_cells(),
      static_cast<std::size_t>(std::max(0, selected_column)));
  // An explicit sideways scroll (PageUp/PageDown) moves the window; moving the
  // selection follows it.
  if (column_offset > 0 && !plan.empty()) {
    const std::size_t start = std::min<std::size_t>(
        static_cast<std::size_t>(column_offset), natural.size() - plan.widths.size());
    plan = table_layout::plan_columns(
        std::vector<std::size_t>(natural.begin() + static_cast<long>(start), natural.end()),
        grid_available_cells(), 0);
    plan.first_column = start;
  }
  return plan;
}


ftxui::Element App::render_sidebar() const {
  Elements entries;
  entries.push_back(ftxui::text(fit_text("DATABASE OBJECTS", kSidebarWidth - 4, false)) |
                    ftxui::bold | ftxui::color(ftxui::Color::Cyan));

  const int visible = std::max(1, term_height_ - kChromeHeight - 2);
  int first = 0;
  if (selected_object_ >= visible) first = selected_object_ - visible + 1;
  const int last = std::min<int>(static_cast<int>(objects_.size()), first + visible);

  for (int i = first; i < last; ++i) {
    const auto& object = objects_[static_cast<std::size_t>(i)];
    const bool active = i == selected_object_;
    const bool focused = active_panel_ == Panel::Structure;
    const std::string label =
        fit_text(object_glyph(object.kind) + " " + object.name, kSidebarWidth - 4, false);
    Element line = ftxui::text(label);
    if (active) {
      line = line | ftxui::bold |
             (focused ? ftxui::bgcolor(ftxui::Color::Blue) | ftxui::color(ftxui::Color::White)
                      : ftxui::bgcolor(ftxui::Color::GrayDark));
    }
    entries.push_back(line);
  }
  for (int i = last; i < first + visible; ++i) entries.push_back(ftxui::text(""));

  Element panel = ftxui::vbox(std::move(entries)) | ftxui::borderLight;
  if (active_panel_ == Panel::Structure) panel = panel | ftxui::focus;
  return panel | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, kSidebarWidth);
}


ftxui::Element App::render_grid_header(
    const services::PageResult& data, const std::vector<std::size_t>& widths,
    const std::optional<std::string>& sort_column,
    services::SortDirection sort_direction, int selected_column, int first_column,
    int last_column) const {
  Elements cells;
  cells.push_back(ftxui::text(fit_text("#", kRowNumberWidth, true) + " ") | ftxui::bold |
                  ftxui::color(ftxui::Color::White));

  // Same window as render_grid_row: a header that ignored the offset would
  // label the wrong column as soon as the grid is scrolled sideways.
  for (int column = std::max(0, first_column);
       column < std::min(last_column, static_cast<int>(data.columns.size())); ++column) {
    const bool active = column == selected_column;
    const bool sorted = sort_column.has_value() && *sort_column == data.columns[column].name;
    std::string label = data.columns[column].name;
    if (sorted) label += sort_direction == services::SortDirection::Descending ? " v" : " ^";

    Element cell =
        ftxui::text(" " + fit_text(label, widths[static_cast<std::size_t>(column)], false)) |
        ftxui::bold;
    cell = active ? cell | ftxui::color(ftxui::Color::Black) |
                        ftxui::bgcolor(ftxui::Color::Cyan) | ftxui::underlined
                  : cell | ftxui::color(ftxui::Color::CyanLight);
    cells.push_back(cell);
  }
  return ftxui::hbox(std::move(cells));
}


ftxui::Element App::render_grid_row(
    const services::PageResult& data, const std::vector<std::size_t>& widths,
    std::size_t row_index, long long first_row_number, int selected_row, int selected_column,
    bool highlight_column, int first_column, int last_column) const {
  const auto& row = data.row(row_index);
  const bool selected = static_cast<int>(row_index) == selected_row;

  Elements cells;
  const std::string row_number = std::to_string(first_row_number + static_cast<long long>(row_index));
  cells.push_back(ftxui::text(fit_text(row_number, kRowNumberWidth, true) + " ") | ftxui::dim);

  for (int column = std::max(0, first_column);
       column < std::min(last_column, static_cast<int>(row.size())); ++column) {
    const auto& value = row[static_cast<std::size_t>(column)];
    const bool numeric = column_is_numeric(data.columns[static_cast<std::size_t>(column)].declared_type);
    Element cell = ftxui::text(
        " " + fit_text(value.to_display_string(), widths[static_cast<std::size_t>(column)], numeric));

    switch (value.type()) {
      case database::SqlType::Null:
        cell = cell | ftxui::dim | ftxui::color(ftxui::Color::GrayDark);
        break;
      case database::SqlType::Integer:
      case database::SqlType::Real:
        cell = cell | ftxui::color(ftxui::Color::CyanLight);
        break;
      case database::SqlType::Blob:
        cell = cell | ftxui::color(ftxui::Color::MagentaLight);
        break;
      case database::SqlType::Text:
        break;
    }

    if (selected) cell = cell | ftxui::bgcolor(ftxui::Color::Blue);
    if (highlight_column && column == selected_column) {
      cell = cell | ftxui::bold | ftxui::color(ftxui::Color::White);
    }
    cells.push_back(cell);
  }

  Element line = ftxui::hbox(std::move(cells));
  return selected ? line | ftxui::bgcolor(ftxui::Color::Blue) : line;
}


ftxui::Element App::render_grid(const services::PageResult& data, const std::string& title,
                                int selected_row, int selected_column,
                                const std::optional<std::string>& sort_column,
                                services::SortDirection sort_direction, bool focused,
                                int column_offset, bool manual_widths) const {
  if (data.columns.empty()) {
    Element panel = ftxui::vbox({
                        ftxui::text(title) | ftxui::bold,
                        ftxui::separatorLight(),
                        ftxui::vbox({ftxui::text(" No rows to display ")}) | ftxui::flex,
                    }) |
                    ftxui::borderLight;
    if (focused) panel = panel | ftxui::focus;
    return panel | ftxui::flex;
  }

  const auto plan = grid_plan(data, selected_column, column_offset, manual_widths);
  std::vector<std::size_t> widths(data.columns.size(), kMinColumnWidth);
  for (std::size_t i = 0; i < plan.widths.size(); ++i) {
    widths[plan.first_column + i] = plan.widths[i];
  }
  const int first_column = static_cast<int>(plan.first_column);
  const int last_column = first_column + static_cast<int>(plan.widths.size());
  const int visible = std::max(1, term_height_ - kChromeHeight);
  int first = 0;
  if (selected_row >= visible) first = selected_row - visible + 1;
  const int last = std::min<int>(static_cast<int>(data.rows.size()), first + visible);

  Elements lines;
  lines.push_back(render_grid_header(data, widths, sort_column, sort_direction, selected_column,
                                     first_column, last_column));
  lines.push_back(ftxui::separatorLight());
  const long long base = data.page_size > 0 ? data.page * data.page_size : 0;
  for (int i = first; i < last; ++i) {
    lines.push_back(render_grid_row(data, widths, static_cast<std::size_t>(i), base, selected_row,
                                    selected_column, focused, first_column, last_column));
  }
  for (int i = last; i < first + visible; ++i) lines.push_back(ftxui::text(""));

  Element panel = ftxui::vbox({
                      ftxui::text(title) | ftxui::bold,
                      ftxui::separatorLight(),
                      ftxui::vbox(std::move(lines)) | ftxui::flex,
                  }) |
                  ftxui::borderLight;
  if (focused) panel = panel | ftxui::focus;
  return panel | ftxui::flex;
}


}  // namespace dbexplorer::ui
