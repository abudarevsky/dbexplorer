#include "dbexplorer/ui/app.hpp"
#include "dbexplorer/ui/table_layout.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <numeric>
#include <utility>

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::ui {

namespace {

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
std::string fit_text(const std::string& text, std::size_t width, bool align_right) {
  // Widths are terminal cells, not bytes: CJK and emoji are two cells wide and
  // a combining mark is none, so counting characters would misalign every row.
  return table_layout::fit_to_cells(text, width, align_right);
}

std::string object_glyph(models::ObjectKind kind) {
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

bool column_is_numeric(const std::string& declared_type) {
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
std::string format_milliseconds(double milliseconds) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.2f", milliseconds);
  return buffer;
}

// Drops the "SQL <statement>: " prefix so that status lines stay readable.
std::string explain(const std::string& message) {
  const std::string prefix = "SQL ";
  if (message.rfind(prefix, 0) != 0) return message;
  const std::size_t separator = message.find(": ");
  if (separator == std::string::npos) return message;
  return message.substr(separator + 2);
}

std::string plural(std::size_t count, const std::string& singular) {
  return std::to_string(count) + " " + singular + (count == 1 ? "" : "s");
}

// Splits text into lines, preserving empty trailing lines.
std::vector<std::string> split_lines(const std::string& text) {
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

}  // namespace

App::App(std::filesystem::path database_path, bool read_only) : read_only_(read_only) {
  database_ = database::make_sqlite_database();
  schema_service_ = std::make_unique<services::SchemaService>(*database_);
  schema_cache_ = std::make_unique<services::SchemaCache>(*schema_service_);
  table_data_ = std::make_unique<services::TableDataService>(*database_, schema_cache_.get());
  query_service_ = std::make_unique<services::QueryService>(*database_);
  editor_ = std::make_unique<services::DataEditor>(*database_, *schema_service_);
  database_service_ = std::make_unique<services::DatabaseService>(*database_);
  export_service_ = std::make_unique<services::ExportService>(*database_);
  history_ = std::make_unique<services::QueryHistory>(services::QueryHistory::default_path());
  history_->load();
  const std::string history_problem = history_->last_error();

  database_->open(database_path, read_only);
  refresh_objects();
  if (!objects_.empty()) select_object(0);
  if (!history_problem.empty()) status_message_ = history_problem;
}

App::~App() {
  // A transaction left open by an unexpected exit would hold a write lock;
  // roll it back explicitly instead of relying on process teardown. Cleanup
  // must not throw: an exception escaping a destructor is a termination.
  if (editor_ != nullptr) {
    try {
      editor_->discard_pending();
    } catch (...) {
    }
  }
}

// --- state helpers ---------------------------------------------------------

void App::set_status(std::string message) { status_message_ = std::move(message); }

bool App::has_selection() const {
  return selected_object_ >= 0 &&
         static_cast<std::size_t>(selected_object_) < objects_.size();
}

std::string App::status_text() const {
  // The message goes first so that errors stay visible even on narrow
  // terminals; the details follow behind it.
  std::string text = " " + database_->path().filename().string() +
                     (read_only_ ? " (read-only)" : "") + "  |  " + status_message_;
  if (view_ == View::Editor) {
    text += "SQL editor  |  ";
    text += plural(query_statement_count_, "statement") + "  |  ";
    if (query_executed_) {
      text += format_milliseconds(query_elapsed_ms_) + " ms  |  ";
      text += query_result_.total_rows > 0
                  ? std::to_string(query_result_.total_rows) + " rows returned  |  "
                  : std::to_string(query_changes_) + " rows changed  |  ";
    }
  } else if (has_selection()) {
    text += objects_[static_cast<std::size_t>(selected_object_)].name + "  |  ";
    if (editor_ != nullptr && editor_->has_pending_changes()) {
      text += std::to_string(editor_->pending_count()) + " unsaved  |  ";
    }
    text += std::to_string(page_.total_rows) + " rows  |  ";
    const long long pages = page_.page_size > 0
                                ? (page_.total_rows + page_.page_size - 1) / page_.page_size
                                : 1;
    text += "page " + std::to_string(current_page_ + 1) + "/" +
            std::to_string(std::max<long long>(1, pages)) + "  |  ";
    if (sort_column_.has_value()) {
      text += "sorted by " + *sort_column_ + " " +
              (sort_direction_ == services::SortDirection::Descending ? "desc" : "asc") + "  |  ";
    }
    if (!filter_applied_.empty()) text += "filter: " + filter_applied_ + "  |  ";
  }
  return text;
}

// --- data loading ----------------------------------------------------------

void App::refresh_objects() {
  const int previous = selected_object_;
  // An explicit refresh (F5) is the user asking for fresh metadata.
  schema_cache_->invalidate();
  objects_ = schema_cache_->objects();
  schema_loaded_ = false;
  if (objects_.empty()) {
    selected_object_ = -1;
    return;
  }
  selected_object_ =
      (previous >= 0 && previous < static_cast<int>(objects_.size())) ? previous : 0;
}

void App::select_object(std::size_t index) {
  if (index >= objects_.size()) return;
  selected_object_ = static_cast<int>(index);
  current_page_ = 0;
  selected_row_ = 0;
  selected_column_ = 0;
  column_offset_ = 0;
  schema_loaded_ = false;
  schema_scroll_ = 0;
  const auto& object = objects_[static_cast<std::size_t>(selected_object_)];
  if (object.kind == models::ObjectKind::Table || object.kind == models::ObjectKind::View) {
    row_identity_ = editor_->row_identity(object.name);
    if (!row_identity_.has_value()) {
      set_status(object.name + " has no addressable primary key: rows can only be " +
                 "read or appended, not edited or deleted");
    }
    object_definition_.clear();
    reload_page();
  } else {
    // Indexes and triggers have no rows: show their definition instead.
    page_ = services::PageResult{};
    row_identity_.reset();
    selected_row_ = 0;
    selected_column_ = 0;
    try {
      object_definition_ = database_service_->object_definition(object.name);
      set_status("");
    } catch (const database::DatabaseError& error) {
      object_definition_.clear();
      set_status(std::string{"Error: "} + explain(error.what()));
    }
  }
}

void App::reload_page() {
  if (!has_selection()) {
    page_ = services::PageResult{};
    return;
  }

  services::PageRequest request;
  request.table = objects_[static_cast<std::size_t>(selected_object_)].name;
  request.page = current_page_;
  request.page_size = page_sizes_[page_size_index_];
  request.sort_column = sort_column_;
  request.sort_direction = sort_direction_;
  request.filter = filter_applied_;
  // A filtered count cannot be cached: it depends on the filter text. Without a
  // filter the cached total avoids a COUNT(*) scan on every navigation.
  if (filter_applied_.empty()) request.known_total_rows = schema_cache_->row_count(request.table);
  try {
    page_ = table_data_->fetch_page(request);
    selected_row_ =
        std::clamp(selected_row_, 0, std::max<int>(0, static_cast<int>(page_.rows.size()) - 1));
    selected_column_ =
        std::clamp(selected_column_, 0, std::max<int>(0, static_cast<int>(page_.columns.size()) - 1));
    set_status("");
  } catch (const database::DatabaseError& error) {
    page_ = services::PageResult{};
    set_status(std::string{"Error: "} + error.what());
  }
}

void App::load_schema() {
  if (!has_selection()) return;
  try {
    table_schema_ =
        schema_cache_->describe(objects_[static_cast<std::size_t>(selected_object_)].name);
    schema_loaded_ = true;
    schema_scroll_ = 0;
  } catch (const database::DatabaseError& error) {
    schema_loaded_ = false;
    set_status(std::string{"Error: "} + error.what());
  }
}

bool App::grid_transaction_blocks(const char* operation) {
  if (editor_ == nullptr || !editor_->in_transaction()) return false;
  set_status(std::string{operation} + " is blocked: a grid edit transaction is open (" +
             std::to_string(editor_->pending_count()) +
             " unsaved change(s)). Press Ctrl+S to save it or Ctrl+Z to discard it first.");
  return true;
}

void App::explain_first_statement() {
  if (database_ == nullptr || !database_->is_open()) {
    set_status("No database connection");
    return;
  }
  std::unique_ptr<database::ScriptScanner> scanner;
  std::string statement;
  try {
    // The backend parser, not a hand-rolled scan: a quoted semicolon or a
    // trigger body must not be mistaken for the end of the first statement.
    scanner = database_->open_script(sql_buffer_.text());
    if (!scanner->next(statement)) {
      set_status(scanner->error().empty() ? "Nothing to explain" : "Explain failed: " +
                                                             explain(scanner->error()));
      return;
    }
    const auto result = database_->execute("EXPLAIN QUERY PLAN " + statement);
    services::PageResult page;
    page.columns = result.columns();
    page.rows = result.rows();
    page.total_rows = static_cast<long long>(result.row_count());
    page.page = 0;
    page.page_size = page.total_rows;
    apply_query_result(page, "Query plan");
  } catch (const database::DatabaseError& error) {
    set_status("Explain failed: " + explain(error.what()));
  }
}

void App::execute_query() {
  if (grid_transaction_blocks("Running SQL")) return;
  const auto policy = query_continue_on_error_ ? services::ScriptPolicy::ContinueOnError
                                               : services::ScriptPolicy::StopOnError;
  const auto outcome = query_service_->run(sql_buffer_.text(), policy);
  query_statements_ = outcome.statements;
  query_attempted_ = outcome.attempted;
  query_statement_count_ = outcome.statements.size();
  query_changes_ = outcome.changes;
  query_elapsed_ms_ = outcome.elapsed_milliseconds;
  query_errors_ = outcome.errors;
  query_truncation_notice_.clear();
  if (outcome.truncated) {
    query_truncation_notice_ =
        "Result truncated: only the first " + std::to_string(outcome.result.rows.size()) + " row(s)" +
        (outcome.truncation_reason == "bytes" ? " fit the memory budget" : " are shown") +
        (outcome.rows_dropped > 0 ? " (about " + std::to_string(outcome.rows_dropped) + " more)" : "") +
        " — add LIMIT or raise the query budget";
  }
  query_executed_ = true;
  apply_query_result(outcome.result, "");

  if (outcome.failed()) {
    set_status("Query failed: " + explain(query_errors_.front()));
    // A script that created or dropped objects leaves the object list stale, so
    // it is refreshed whenever part of the script did run.
    if (outcome.succeeded > 0) refresh_objects_after_script();
    return;
  }
  history_->append(sql_buffer_.text());
  // A history problem must never stop the query the user just ran, so it is
  // reported in the status line instead of thrown or ignored.
  if (!history_->last_error().empty()) status_message_ = history_->last_error();
  if (outcome.succeeded > 0) refresh_objects_after_script();

  std::string summary = std::to_string(query_changes_) + " rows changed";
  if (query_result_.total_rows > 0) {
    summary = std::to_string(query_result_.total_rows) + " rows returned";
  }
  summary += " in " + format_milliseconds(outcome.elapsed_milliseconds) + " ms";
  if (outcome.truncated) summary += "  (truncated: add LIMIT for the rest)";
  if (outcome.statements.size() > 1) {
    summary += "  (" + std::to_string(outcome.succeeded) + "/" +
               std::to_string(outcome.statements.size()) + " statements)";
  }
  set_status(summary);
}

App::UiSnapshot App::snapshot() const {
  UiSnapshot state;
  state.view = view_;
  state.overlay = overlay_;
  state.status = status_message_;
  state.sql_text = sql_buffer_.text();
  state.prompt_text = prompt_buffer_.text();
  state.query_executed = query_executed_;
  state.query_pane_focused = query_pane_focused_;
  state.query_selected_row = query_selected_row_;
  state.query_selected_column = query_selected_column_;
  state.query_column_offset = query_column_offset_;
  for (const auto& column : query_result_.columns) state.query_columns.push_back(column.name);
  state.query_rows = query_result_.rows.size();
  state.query_changes = query_changes_;
  state.query_errors = query_errors_;
  state.query_truncation_notice = query_truncation_notice_;
  state.help_open = overlay_ == Overlay::Help;
  state.help_scroll = help_scroll_;
  {
    // The results pane, so a test can check the column window it would draw.
    const auto plan = grid_plan(query_result_, query_selected_column_, query_column_offset_);
    state.query_first_visible_column = static_cast<int>(plan.first_column);
    state.query_visible_columns = static_cast<int>(plan.widths.size());
  }
  for (const auto& object : objects_) state.object_names.push_back(object.name);
  return state;
}

void App::apply_query_result(const services::PageResult& result, const std::string& status) {
  query_result_ = result;
  // A new result set always starts a fresh selection: keeping a row index from
  // the previous query would point at a different (or missing) row.
  query_selected_row_ = 0;
  query_selected_column_ = 0;
  query_column_offset_ = 0;
  if (!status.empty()) set_status(status);
}

// The page F7 exports. The SQL view exports what the user is looking at, not
// silently the table page from another view.
const services::PageResult& App::export_source() const {
  if (view_ == View::Editor && export_source_is_query_) return query_result_;
  return page_;
}

// Relists objects after a script that ran at least one statement: DDL changes
// the object list, and a stale list is worse than an extra query.
void App::refresh_objects_after_script() {
  try {
    schema_cache_->invalidate();
    objects_ = schema_cache_->objects();
  } catch (const database::DatabaseError&) {
    // Leaving the previous list in place is harmless; the next navigation
    // refreshes it anyway.
    return;
  }
  if (has_selection()) {
    const std::string name = current_table();
    for (std::size_t i = 0; i < objects_.size(); ++i) {
      if (objects_[i].name == name) {
        selected_object_ = static_cast<int>(i);
        break;
      }
    }
  }
}

// --- navigation ------------------------------------------------------------

void App::move_object_selection(int delta) {
  if (objects_.empty()) return;
  const int next = std::clamp(selected_object_ + delta, 0,
                              static_cast<int>(objects_.size()) - 1);
  if (next == selected_object_) return;
  select_object(static_cast<std::size_t>(next));
}

void App::set_terminal_size(int width, int height) {
  term_width_ = std::max(1, width);
  term_height_ = std::max(1, height);
}

void App::move_row_selection(int delta) {
  if (page_.rows.empty()) return;
  selected_row_ = std::clamp(selected_row_ + delta, 0, static_cast<int>(page_.rows.size()) - 1);
}

void App::move_column_selection(int delta) {
  if (page_.columns.empty()) return;
  selected_column_ =
      std::clamp(selected_column_ + delta, 0, static_cast<int>(page_.columns.size()) - 1);
  // The window is whatever fits the terminal, so the selection is kept visible by
  // asking the planner rather than by assuming a fixed number of columns.
  column_offset_ = static_cast<int>(grid_plan(page_, selected_column_, 0).first_column);
}

// How many columns fit right now; used as the page step for sideways scrolling.
int App::visible_column_count(const services::PageResult& data) const {
  const auto plan = grid_plan(data, selected_column_, column_offset_);
  return std::max(1, static_cast<int>(plan.widths.size()));
}

void App::scroll_columns(int delta) {
  if (page_.columns.empty()) return;
  column_offset_ = std::clamp(column_offset_ + delta, 0,
                              std::max(0, static_cast<int>(page_.columns.size()) - 1));
}

void App::change_page(int delta) {
  const long long page_size = page_sizes_[page_size_index_];
  const long long pages = page_size > 0 ? (page_.total_rows + page_size - 1) / page_size : 1;
  const long long next = std::clamp(current_page_ + delta, 0LL, std::max<long long>(0, pages - 1));
  if (next == current_page_) return;
  current_page_ = next;
  selected_row_ = 0;
  reload_page();
}

void App::goto_first_or_last_page(bool last) {
  const long long page_size = page_sizes_[page_size_index_];
  const long long pages = page_size > 0 ? (page_.total_rows + page_size - 1) / page_size : 1;
  const long long target = last ? std::max<long long>(0, pages - 1) : 0;
  if (target == current_page_) return;
  current_page_ = target;
  selected_row_ = 0;
  reload_page();
}

void App::change_page_size(int delta) {
  const long next = static_cast<long>(page_size_index_) + delta;
  if (next < 0 || static_cast<std::size_t>(next) >= page_sizes_.size()) return;
  page_size_index_ = static_cast<std::size_t>(next);
  current_page_ = 0;
  selected_row_ = 0;
  reload_page();
  set_status("Page size: " + std::to_string(page_sizes_[page_size_index_]));
}

void App::cycle_sort() {
  if (page_.columns.empty() || selected_column_ < 0) return;
  const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
  if (!sort_column_.has_value() || *sort_column_ != column) {
    sort_column_ = column;
    sort_direction_ = services::SortDirection::Ascending;
  } else if (sort_direction_ == services::SortDirection::Ascending) {
    sort_direction_ = services::SortDirection::Descending;
  } else {
    sort_column_.reset();
  }
  current_page_ = 0;
  selected_row_ = 0;
  reload_page();
}

void App::apply_filter() {
  filter_applied_ = filter_buffer_.text();
  current_page_ = 0;
  selected_row_ = 0;
  overlay_ = Overlay::None;
  reload_page();
}

// --- SQL editor cursor -----------------------------------------------------

std::size_t App::cursor_line() const { return sql_buffer_.line(); }

// Character column of the cursor, counted in characters and not bytes so that
// multibyte text renders and moves consistently.
std::size_t App::cursor_column() const { return sql_buffer_.column(); }

void App::move_cursor(int delta) {
  if (delta > 0) {
    for (int i = 0; i < delta; ++i) sql_buffer_.move_right();
  } else {
    for (int i = 0; i > delta; --i) sql_buffer_.move_left();
  }
}

void App::move_cursor_line(int delta) { sql_buffer_.move_line(delta); }

void App::insert_at_cursor(std::string text) { sql_buffer_.insert(text); }

void App::erase_at_cursor() { sql_buffer_.erase_backward(); }

std::vector<std::string> App::page_columns() const {
  std::vector<std::string> names;
  names.reserve(page_.columns.size());
  for (const auto& column : page_.columns) names.push_back(column.name);
  return names;
}

void App::load_history_entry(std::size_t index) {
  const auto& entries = history_->entries();
  if (index >= entries.size()) return;
  sql_buffer_.set(entries[index].sql);
  overlay_ = Overlay::None;
  set_status("Loaded from history");
}


// --- data editing ----------------------------------------------------------

std::string App::current_table() const {
  if (!has_selection()) return {};
  return objects_[static_cast<std::size_t>(selected_object_)].name;
}

bool App::selection_is_data_bearing() const {
  if (!has_selection()) return false;
  const auto kind = objects_[static_cast<std::size_t>(selected_object_)].kind;
  return kind == models::ObjectKind::Table || kind == models::ObjectKind::View;
}

void App::load_database_info() {
  try {
    database_stats_ = database_service_->collect();
    database_info_loaded_ = true;
    view_ = View::DatabaseInfo;
    set_status("");
  } catch (const database::DatabaseError& error) {
    database_info_loaded_ = false;
    set_status(std::string{"Error: "} + explain(error.what()));
  }
}

void App::inspect_selected_value() {
  if (page_.rows.empty() || selected_row_ < 0) return;
  if (selected_column_ < 0 ||
      static_cast<std::size_t>(selected_column_) >= page_.columns.size()) return;
  const auto& row = page_.row(static_cast<std::size_t>(selected_row_));
  if (static_cast<std::size_t>(selected_column_) >= row.size()) return;
  const auto& value = row[static_cast<std::size_t>(selected_column_)];
  inspector_text_ = page_.columns[static_cast<std::size_t>(selected_column_)].name + ":\n" +
                    (value.is_null() ? std::string{"NULL"} : value.to_display_string());
  overlay_ = Overlay::Inspect;
  inspector_scroll_ = 0;
}

bool App::editing_allowed() const {
  if (read_only_) return false;
  if (!database_->is_open()) return false;
  return has_selection();
}

void App::edit_selected_cell() {
  if (read_only_) {
    set_status("Database is open read-only");
    return;
  }
  if (!editing_allowed()) {
    set_status("No table selected");
    return;
  }
  if (!row_identity_.has_value()) {
    set_status("Table has no addressable primary key: cells cannot be edited safely");
    return;
  }
  if (selected_row_ < 0 || selected_row_ >= static_cast<int>(page_.rows.size())) return;
  const auto& row = page_.row(static_cast<std::size_t>(selected_row_));
  if (selected_column_ < 0 ||
      static_cast<std::size_t>(selected_column_) >= page_.columns.size()) return;
  if (!editor_->identity_values_for_row(*row_identity_, page_columns(), row).has_value()) {
    set_status("Row cannot be edited: a key column is missing or NULL in this row");
    return;
  }

  const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
  const auto value = row[static_cast<std::size_t>(selected_column_)];
  const std::string initial =
      value.is_null() ? std::string{} : value.to_display_string();
  open_prompt(PromptMode::EditCell, "Value of " + column + " (empty = NULL)", initial);
}

void App::insert_row() {
  if (read_only_) {
    set_status("Database is open read-only");
    return;
  }
  if (!editing_allowed()) {
    set_status("No table selected");
    return;
  }
  const auto table = current_table();
  const std::size_t previous_pending = editor_->pending_count();
  std::vector<database::SqlValue> values(page_.columns.size());
  try {
    editor_->insert_row(table, values);
    reload_page();
    selected_row_ = static_cast<int>(page_.rows.size()) - 1;
    set_status("New row added - press F4 to fill in the cells, Ctrl+S to commit");
  } catch (const database::DatabaseError& error) {
    // The failed insert is undone by its own savepoint; the edits that were
    // already pending stay pending.
    set_status(std::string{"Insert failed: "} + explain(error.what()) +
               (editor_->pending_count() > previous_pending
                    ? std::string{}
                    : " (earlier pending changes are untouched)"));
  }
}

void App::delete_selected_row() {
  if (read_only_) {
    set_status("Database is open read-only");
    return;
  }
  if (!editing_allowed()) return;
  if (!row_identity_.has_value()) {
    set_status("Table has no addressable primary key: rows cannot be deleted safely");
    return;
  }
  if (selected_row_ < 0 || selected_row_ >= static_cast<int>(page_.rows.size())) return;
  const auto& row = page_.row(static_cast<std::size_t>(selected_row_));
  const auto keys = editor_->identity_values_for_row(*row_identity_, page_columns(), row);
  if (!keys.has_value()) {
    set_status("Row cannot be deleted: a key column is missing or NULL in this row");
    return;
  }
  pending_identity_ = row_identity_;
  pending_delete_keys_ = *keys;

  std::string label = "row #" + std::to_string(selected_row_ + 1);
  for (std::size_t column = 0; column < std::min<std::size_t>(row.size(), 3); ++column) {
    label += " [" + row[column].to_display_string() + "]";
  }
  ask_confirm("Delete " + label + " from " + current_table() + "?",
              ConfirmAction::DeleteRow);
}

void App::commit_changes() {
  if (read_only_) {
    set_status("Database is open read-only");
    return;
  }
  if (!editor_->in_transaction()) {
    // The connection may still hold a transaction opened by another feature.
    set_status(database_->in_transaction()
                   ? "A transaction is open on this connection, but not owned by the "
                     "grid editor; close it from where it was started"
                   : "Nothing to save");
    return;
  }
  if (!editor_->has_pending_changes()) {
    set_status("Nothing to save");
    return;
  }
  try {
    const std::size_t count = editor_->pending_count();
    editor_->commit();
    reload_page();
    set_status("Saved " + std::to_string(count) + " change(s)");
  } catch (const database::DatabaseError& error) {
    set_status(std::string{"Save failed: "} + explain(error.what()));
  }
}

void App::rollback_changes() {
  if (!editor_->in_transaction()) {
    set_status("Nothing to roll back");
    return;
  }
  try {
    editor_->rollback();
  } catch (const database::DatabaseError& error) {
    set_status(std::string{"Rollback failed: "} + explain(error.what()));
    return;
  }
  reload_page();
  set_status("Changes rolled back");
}

void App::request_exit() {
  if (editor_->has_pending_changes()) {
    ask_confirm("Quit with " + std::to_string(editor_->pending_count()) +
                    " unsaved change(s)? y = commit, n = discard",
                ConfirmAction::QuitWithPendingChanges);
    return;
  }
  exit_confirmed_ = true;
}

// The screen is left only when the exit was actually accepted, so a failed
// commit keeps the session (and its unsaved work) alive.
void App::maybe_exit(ftxui::App& screen) {
  if (!exit_confirmed_) return;
  exit_confirmed_ = false;
  if (editor_ != nullptr) {
    // Pending work is settled by the confirmation flow before this point, so an
    // empty transaction is the only thing left: release it so the write lock
    // goes away immediately instead of waiting for the destructor.
    if (editor_->in_transaction() && !editor_->has_pending_changes()) {
      editor_->discard_pending();
    }
    if (editor_->has_pending_changes()) {
      exit_confirmed_ = false;
      set_status("Quit cancelled: unsaved changes are still pending");
      return;
    }
  }
  screen.Exit();
}

void App::open_prompt(PromptMode mode, std::string label, std::string initial) {
  prompt_mode_ = mode;
  prompt_label_ = std::move(label);
  prompt_buffer_.set(std::move(initial));
  overlay_ = Overlay::Prompt;
}

void App::ask_confirm(std::string message, ConfirmAction action) {
  confirm_message_ = std::move(message);
  confirm_action_ = action;
  overlay_ = Overlay::Confirm;
}

void App::open_export_menu() {
  export_selection_ = 0;
  overlay_ = Overlay::Export;
}

void App::run_export(int selection) {
  // The SQL view can export the query result even when no table is selected,
  // including on a database that has none.
  const bool from_query = view_ == View::Editor && export_source_is_query_;
  if (!from_query && !has_selection()) {
    overlay_ = Overlay::None;
    set_status("No table selected");
    return;
  }
  const std::string table = from_query ? std::string{"query_result"} : current_table();
  std::string suggested = std::filesystem::current_path().string() + "/" + table;
  if (selection == 0) {
    suggested += "_page.csv";
    open_prompt(PromptMode::ExportTarget, "CSV destination for the visible page", suggested);
    export_selection_ = selection;
    return;
  }
  if (selection == 1) {
    suggested += "_page.json";
    open_prompt(PromptMode::ExportTarget, "JSON destination for the visible page", suggested);
    export_selection_ = selection;
    return;
  }
  suggested += ".csv";
  open_prompt(PromptMode::ExportTarget, "CSV destination for the whole table", suggested);
  export_selection_ = selection;
}

void App::import_csv(const std::filesystem::path& source) {
  if (read_only_) {
    set_status("Database is open read-only");
    return;
  }
  if (!has_selection()) {
    set_status("No table selected");
    return;
  }
  if (grid_transaction_blocks("Importing a CSV file")) return;
  dbexplorer::services::TransferResult result;
  try {
    result = export_service_->csv_to_table(current_table(), source);
  } catch (const database::DatabaseError& error) {
    set_status(std::string{"Import failed: "} + explain(error.what()));
    return;
  }
  if (result.warnings.empty()) {
    reload_page();
    set_status("Imported " + std::to_string(result.rows) + " row(s)");
    return;
  }
  // A failed import commits nothing, so the grid is reloaded to show the real
  // state and the message says how many rows were attempted.
  reload_page();
  set_status("Import rolled back (" + std::to_string(result.rows_attempted) +
             " row(s) attempted): " + result.warnings.front());
}

void App::run_export_to(const std::filesystem::path& target, int selection,
                        const services::ExportOptions& options) {
  services::TransferResult result;
  const auto page = export_source();
  try {
    if (selection == 0) {
      result = export_service_->write_csv(page, target, options);
    } else if (selection == 1) {
      result = export_service_->write_json(page, target, options);
    } else if (view_ == View::Editor && export_source_is_query_) {
      // A query result has no table to stream from; the page in hand is all
      // there is, and it is what the user saw.
      result = export_service_->write_csv(page, target, options);
    } else {
      result = export_service_->table_to_csv(current_table(), target, 0, options);
    }
  } catch (const database::DatabaseError& error) {
    set_status(std::string{"Export failed: "} + explain(error.what()));
    return;
  }
  if (result.warnings.empty()) {
    set_status("Exported " + std::to_string(result.rows) + " row(s) to " +
               target.filename().string());
    return;
  }
  const std::string reason = result.warnings.front();
  if (result.warnings.size() == 1 && reason.find("confirm to overwrite") != std::string::npos) {
    // Only ask when the target really exists: a refused database file must not
    // turn into a confirmation the user could accept.
    ask_confirm("Overwrite the existing file " + target.filename().string() + "?",
                ConfirmAction::OverwriteExport);
    pending_export_target_ = target;
    set_status(reason);
    return;
  }
  set_status("Export failed: " + reason);
}

void App::submit_prompt() {
  const PromptMode mode = prompt_mode_;
  const std::string text = prompt_buffer_.text();
  overlay_ = Overlay::None;
  prompt_mode_ = PromptMode::None;

  switch (mode) {
    case PromptMode::Filter:
      filter_buffer_.set(text);
      apply_filter();
      return;
    case PromptMode::EditCell: {
      if (!row_identity_.has_value() || selected_row_ < 0) return;
      if (selected_row_ >= static_cast<int>(page_.rows.size())) return;
      if (selected_column_ < 0 ||
          static_cast<std::size_t>(selected_column_) >= page_.columns.size()) return;
      const auto& row = page_.row(static_cast<std::size_t>(selected_row_));
      const auto keys = editor_->identity_values_for_row(*row_identity_, page_columns(), row);
      if (!keys.has_value()) {
        set_status("Row cannot be edited: a key column is missing or NULL in this row");
        return;
      }
      const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
      database::SqlValue value = text.empty() ? database::SqlValue{}
                                              : database::SqlValue{text};
      try {
        editor_->update_value(current_table(), *row_identity_, *keys, column, value);
        reload_page();
        set_status("Cell updated - Ctrl+S to commit, Ctrl+Z to discard");
      } catch (const database::DatabaseError& error) {
        // Only this edit was undone; the pending edits from before survive.
        set_status(std::string{"Update failed: "} + explain(error.what()));
      }
      return;
    }
    case PromptMode::ImportCsv:
      import_csv(std::filesystem::path{text});
      return;
    case PromptMode::ExportTarget:
      run_export_to(std::filesystem::path{text}, export_selection_, {});
      return;
    case PromptMode::None:
      return;
  }
}

void App::submit_confirm(bool accept) {
  const ConfirmAction action = confirm_action_;
  overlay_ = Overlay::None;
  confirm_message_.clear();

  switch (action) {
    case ConfirmAction::DeleteRow:
      if (accept) {
        // The row to delete was captured when the dialog was opened.
        if (!pending_identity_.has_value() || pending_delete_keys_.empty()) {
          set_status("Nothing selected to delete");
          return;
        }
        try {
          editor_->delete_row(current_table(), *pending_identity_, pending_delete_keys_);
          selected_row_ = std::clamp(selected_row_, 0,
                                     std::max<int>(0, static_cast<int>(page_.rows.size()) - 2));
          reload_page();
          set_status("Row deleted - Ctrl+S to commit, Ctrl+Z to discard");
        } catch (const database::DatabaseError& error) {
          set_status(std::string{"Delete failed: "} + explain(error.what()));
        }
        pending_identity_.reset();
        pending_delete_keys_.clear();
      }
      return;
    case ConfirmAction::RollbackChanges:
      if (accept) rollback_changes();
      return;
    case ConfirmAction::OverwriteExport:
      if (accept && pending_export_target_.has_value()) {
        const auto target = *pending_export_target_;
        pending_export_target_.reset();
        run_export_to(target, export_selection_,
                      services::ExportOptions{.overwrite_existing = true});
      } else {
        // Declining leaves the existing file untouched.
        pending_export_target_.reset();
        set_status("Export cancelled: the existing file was left as it was");
      }
      return;
    case ConfirmAction::QuitWithPendingChanges:
      if (accept) {
        commit_changes();
        // Only a successful save (or an already clean editor) may exit; a
        // deferred foreign key or a locked database keeps the session open.
        if (editor_->has_pending_changes()) {
          set_status("Quit cancelled: the save did not complete");
          return;
        }
        exit_confirmed_ = true;
      } else {
        rollback_changes();
        if (editor_->in_transaction()) {
          set_status("Quit cancelled: the changes could not be discarded");
          return;
        }
        exit_confirmed_ = true;
      }
      return;
  }
}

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
                                        int selected_column, int column_offset) const {
  const std::vector<std::size_t> natural = compute_column_widths(data);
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
                                int column_offset) const {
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

  const auto plan = grid_plan(data, selected_column, column_offset);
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
  Element integrity = ftxui::text("  OK") | ftxui::bold | ftxui::color(ftxui::Color::Green);
  if (stats.integrity != "ok") {
    integrity = ftxui::text("  " + stats.integrity) | ftxui::bold |
                ftxui::color(ftxui::Color::RedLight);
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
        ftxui::text(rows < 0 ? std::string{"unreadable"} : std::to_string(rows)),
    }));
  }
  lines.push_back(ftxui::separatorLight());
  lines.push_back(ftxui::text(" F9 / Esc back ") | ftxui::dim);

  Element panel = ftxui::vbox({
                      ftxui::text(" Database information ") | ftxui::bold,
                      ftxui::vbox(std::move(lines)) | ftxui::flex,
                  }) |
                  ftxui::borderLight | ftxui::focus;
  return panel | ftxui::flex;
}

ftxui::Element App::render_inspector() const {
  const auto lines = split_lines(inspector_text_);
  // A long value (a BLOB description, a wide row) does not fit a short terminal;
  // the pane scrolls instead of cutting the value off silently.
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
                     sort_direction_, active_panel_ == Panel::Data, column_offset_);
}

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
      const std::size_t character_end = std::min(column + 4, text.size());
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

ftxui::Element App::render_history_overlay() const {
  const auto& entries = history_->entries();
  Elements lines;
  lines.push_back(ftxui::text(" Query history  (most recent last) ") | ftxui::bold |
                  ftxui::color(ftxui::Color::Yellow));
  lines.push_back(ftxui::separatorLight());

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
      row("Esc", "Back or cancel"),
      row("Up / Down", "Move selection or scroll"),
      row("Left / Right", "Move between columns or cursor"),
      row("s", "Cycle sort on the selected column"),
      row("PgUp / PgDn", "Previous / next page"),
      row("Home / End", "First / last row of the page"),
      row("Ctrl+Up/Down", "First / last page"),
      row("Ctrl+Left/Right", "Scroll columns"),
      row("[ / ]", "Smaller / larger page size"),
      row("Ctrl+F", "Filter rows by text"),
      row("F4", "Edit the selected cell"),
      row("n", "Insert a new row (NULL values)"),
      row("d / Del", "Delete the selected row"),
      row("Ctrl+S", "Commit pending changes"),
      row("Ctrl+Z", "Roll back pending changes"),
      row("F7", "Export the focused page or query result"),
      row("p", "Import a CSV file into the table"),
      row("F9", "Database information and integrity check"),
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
  const std::string hints =
      editor_ != nullptr && editor_->has_pending_changes()
          ? " Ctrl+S save | F1 help "
          : " F1 help | F10 quit ";
  return ftxui::hbox({
             ftxui::text(status_text()) | ftxui::color(ftxui::Color::Black) |
                 ftxui::bgcolor(ftxui::Color::GrayLight) | ftxui::flex,
             ftxui::text(hints) | ftxui::color(ftxui::Color::Black) |
                 ftxui::bgcolor(ftxui::Color::GrayLight),
         });
}

// --- keyboard --------------------------------------------------------------

bool App::handle_filter_event(const ftxui::Event& event) {
  if (event == ftxui::Event::Escape) {
    filter_buffer_.set(filter_applied_);
    overlay_ = Overlay::None;
    return true;
  }
  if (event == ftxui::Event::Return) {
    apply_filter();
    return true;
  }
  if (event == ftxui::Event::Backspace) {
    // Only the filter buffer is edited: the SQL editor keeps its own text and
    // its own cursor.
    filter_buffer_.erase_backward();
    return true;
  }
  if (event == ftxui::Event::Delete) {
    filter_buffer_.erase_forward();
    return true;
  }
  if (event == ftxui::Event::ArrowLeft) {
    filter_buffer_.move_left();
    return true;
  }
  if (event == ftxui::Event::ArrowRight) {
    filter_buffer_.move_right();
    return true;
  }
  if (event.is_character()) {
    filter_buffer_.insert(event.input());
    return true;
  }
  return true;  // swallow everything else while the prompt is open
}

bool App::handle_prompt_event(const ftxui::Event& event) {
  if (event == ftxui::Event::Escape) {
    overlay_ = Overlay::None;
    prompt_mode_ = PromptMode::None;
    return true;
  }
  if (event == ftxui::Event::Return) {
    submit_prompt();
    return true;
  }
  if (event == ftxui::Event::Backspace) {
    prompt_buffer_.erase_backward();
    return true;
  }
  if (event == ftxui::Event::Delete) {
    prompt_buffer_.erase_forward();
    return true;
  }
  if (event == ftxui::Event::ArrowLeft) {
    prompt_buffer_.move_left();
    return true;
  }
  if (event == ftxui::Event::ArrowRight) {
    prompt_buffer_.move_right();
    return true;
  }
  if (event.is_character()) {
    prompt_buffer_.insert(event.input());
    return true;
  }
  return true;
}

bool App::handle_confirm_event(const ftxui::Event& event) {
  if (event == ftxui::Event::Escape) {
    overlay_ = Overlay::None;
    // Escape always cancels the quit; nothing is committed or discarded.
    if (confirm_action_ == ConfirmAction::QuitWithPendingChanges) {
      set_status("Quit cancelled");
    }
    return true;
  }
  if (event.is_character() && (event.input() == "y" || event.input() == "Y")) {
    submit_confirm(true);
    return true;
  }
  if (event.is_character() && (event.input() == "n" || event.input() == "N")) {
    submit_confirm(false);
    return true;
  }
  return true;
}

bool App::handle_export_event(const ftxui::Event& event) {
  if (event == ftxui::Event::Escape) {
    overlay_ = Overlay::None;
    return true;
  }
  if (event == ftxui::Event::ArrowUp) {
    export_selection_ = std::max(0, export_selection_ - 1);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    export_selection_ = std::min(2, export_selection_ + 1);
    return true;
  }
  if (event == ftxui::Event::Return) {
    run_export(export_selection_);
    return true;
  }
  return true;
}

bool App::handle_database_info_event(const ftxui::Event& event) {
  if (event == ftxui::Event::F9 || event == ftxui::Event::Escape ||
      event == ftxui::Event::F6) {
    view_ = View::Browser;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::F5) {
    load_database_info();
    set_status("Statistics refreshed");
    return true;
  }
  return true;
}

bool App::handle_history_event(const ftxui::Event& event) {
  const int count = static_cast<int>(history_->entries().size());
  if (event == ftxui::Event::Escape || event == ftxui::Event::F8) {
    overlay_ = Overlay::None;
    return true;
  }
  if (event == ftxui::Event::ArrowUp) {
    history_selection_ = std::max(0, history_selection_ - 1);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    history_selection_ = std::min(std::max(0, count - 1), history_selection_ + 1);
    return true;
  }
  if (event == ftxui::Event::Return) {
    load_history_entry(static_cast<std::size_t>(
        std::clamp(history_selection_, 0, std::max(0, count - 1))));
    return true;
  }
  return true;
}

// Moves the query result selection, keeping the selection inside the horizontally
// scrolled window exactly like the table grid does.
void App::move_query_selection(int delta_row, int delta_column) {
  if (!query_result_.rows.empty()) {
    query_selected_row_ = std::clamp(query_selected_row_ + delta_row, 0,
                                     static_cast<int>(query_result_.rows.size()) - 1);
  } else {
    query_selected_row_ = 0;
  }
  if (!query_result_.columns.empty()) {
    query_selected_column_ = std::clamp(query_selected_column_ + delta_column, 0,
                                        static_cast<int>(query_result_.columns.size()) - 1);
    query_column_offset_ =
        static_cast<int>(grid_plan(query_result_, query_selected_column_, 0).first_column);
  } else {
    query_selected_column_ = 0;
    query_column_offset_ = 0;
  }
  query_column_offset_ =
      std::clamp(query_column_offset_, 0, std::max(0, static_cast<int>(query_result_.columns.size()) - 1));
}

void App::scroll_query_columns(int delta) {
  query_column_offset_ = std::clamp(query_column_offset_ + delta, 0,
                                    std::max(0, static_cast<int>(query_result_.columns.size()) - 1));
}

bool App::handle_query_result_event(const ftxui::Event& event) {
  if (event == ftxui::Event::Escape) {
    query_pane_focused_ = false;
    set_status("SQL editor focused");
    return true;
  }
  if (event == ftxui::Event::ArrowUp) {
    move_query_selection(-1, 0);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    move_query_selection(1, 0);
    return true;
  }
  if (event == ftxui::Event::ArrowLeft) {
    move_query_selection(0, -1);
    return true;
  }
  if (event == ftxui::Event::ArrowRight) {
    move_query_selection(0, 1);
    return true;
  }
  if (event == ftxui::Event::ArrowLeftCtrl) {
    scroll_query_columns(-visible_column_count(query_result_));
    return true;
  }
  if (event == ftxui::Event::ArrowRightCtrl) {
    scroll_query_columns(visible_column_count(query_result_));
    return true;
  }
  if (event == ftxui::Event::Home) {
    query_selected_row_ = 0;
    return true;
  }
  if (event == ftxui::Event::End) {
    query_selected_row_ = std::max(0, static_cast<int>(query_result_.rows.size()) - 1);
    return true;
  }
  if (event == ftxui::Event::Return) {
    if (query_result_.rows.empty() || query_selected_row_ < 0 ||
        query_selected_column_ < 0 ||
        static_cast<std::size_t>(query_selected_column_) >= query_result_.columns.size()) {
      set_status("Nothing to inspect");
      return true;
    }
    const auto& row = query_result_.row(static_cast<std::size_t>(query_selected_row_));
    if (static_cast<std::size_t>(query_selected_column_) >= row.size()) {
      set_status("Nothing to inspect");
      return true;
    }
    const auto& value = row[static_cast<std::size_t>(query_selected_column_)];
    inspector_text_ = query_result_.columns[static_cast<std::size_t>(query_selected_column_)].name +
                      ":\n" + (value.is_null() ? std::string{"NULL"} : value.to_display_string());
    overlay_ = Overlay::Inspect;
  inspector_scroll_ = 0;
    return true;
  }
  return false;
}

bool App::handle_editor_event(const ftxui::Event& event) {
  // F6 chooses which pane the keys act on, the same meaning it has in the
  // browser view. The editor keeps the arrow keys while it has focus so typing
  // SQL stays natural.
  if (event == ftxui::Event::F6) {
    query_pane_focused_ = !query_pane_focused_;
    set_status(query_pane_focused_ ? "Results pane focused (F6 returns to the editor)"
                                   : "SQL editor focused");
    return true;
  }
  if (event == ftxui::Event::F7) {
    // Export what the user is looking at, not a stale page from another view.
    export_source_is_query_ = query_pane_focused_;
    if (export_source_is_query_ && query_result_.columns.empty()) {
      set_status("Run a statement first");
      return true;
    }
    open_export_menu();
    return true;
  }
  if (query_pane_focused_ && handle_query_result_event(event)) return true;

  if (event == ftxui::Event::Escape) {
    view_ = View::Browser;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::CtrlE) {
    execute_query();
    return true;
  }
  if (event == ftxui::Event::F8) {
    overlay_ = Overlay::History;
    history_selection_ = std::max(0, static_cast<int>(history_->entries().size()) - 1);
    return true;
  }
  if (event == ftxui::Event::CtrlT) {
    explain_first_statement();
    return true;
  }
  if (event == ftxui::Event::F3) {
    load_schema();
    if (schema_loaded_) {
      view_ = View::Schema;
      set_status("");
    }
    return true;
  }
  if (event == ftxui::Event::Backspace) {
    erase_at_cursor();
    return true;
  }
  if (event == ftxui::Event::Delete) {
    sql_buffer_.erase_forward();
    return true;
  }
  if (event == ftxui::Event::Return) {
    insert_at_cursor("\n");
    return true;
  }
  if (event == ftxui::Event::Tab) {
    insert_at_cursor("  ");
    return true;
  }
  if (event == ftxui::Event::ArrowLeft) {
    move_cursor(-1);
    return true;
  }
  if (event == ftxui::Event::ArrowRight) {
    move_cursor(1);
    return true;
  }
  if (event == ftxui::Event::ArrowUp) {
    move_cursor_line(-1);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    move_cursor_line(1);
    return true;
  }
  if (event == ftxui::Event::Home) {
    sql_buffer_.move_home();
    return true;
  }
  if (event == ftxui::Event::End) {
    sql_buffer_.move_end();
    return true;
  }
  if (event.is_character()) {
    insert_at_cursor(event.input());
    return true;
  }
  return true;
}

bool App::handle_schema_event(const ftxui::Event& event) {
  if (event == ftxui::Event::F3 || event == ftxui::Event::Escape ||
      event == ftxui::Event::F6) {
    view_ = View::Browser;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::F5) {
    load_schema();
    set_status("Structure reloaded");
    return true;
  }
  const int visible = std::max(1, term_height_ - kChromeHeight);
  const int max_scroll = std::max(0, schema_line_count_ - visible);
  if (event == ftxui::Event::ArrowUp) {
    schema_scroll_ = std::max(0, schema_scroll_ - 1);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    schema_scroll_ = std::min(max_scroll, schema_scroll_ + 1);
    return true;
  }
  if (event == ftxui::Event::PageDown) {
    schema_scroll_ = std::min(max_scroll, schema_scroll_ + visible);
    return true;
  }
  if (event == ftxui::Event::PageUp) {
    schema_scroll_ = std::max(0, schema_scroll_ - visible);
    return true;
  }
  if (event == ftxui::Event::Home) {
    schema_scroll_ = 0;
    return true;
  }
  if (event == ftxui::Event::End) {
    schema_scroll_ = max_scroll;
    return true;
  }
  return true;
}

bool App::handle_browser_event(const ftxui::Event& event) {
  if (event == ftxui::Event::F2) {
    view_ = View::Editor;
    query_pane_focused_ = false;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::F3) {
    load_schema();
    if (schema_loaded_) {
      view_ = View::Schema;
      set_status("");
    }
    return true;
  }
  if (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown) {
    const int delta = event == ftxui::Event::ArrowDown ? 1 : -1;
    if (active_panel_ == Panel::Structure) move_object_selection(delta);
    else move_row_selection(delta);
    return true;
  }
  if (event == ftxui::Event::Return && active_panel_ == Panel::Structure) {
    active_panel_ = Panel::Data;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::Return && active_panel_ == Panel::Data) {
    inspect_selected_value();
    return true;
  }
  if (active_panel_ == Panel::Structure) {
    if (event == ftxui::Event::ArrowLeft) active_panel_ = Panel::Data;
    return true;
  }

  if (event == ftxui::Event::ArrowLeft) {
    move_column_selection(-1);
    return true;
  }
  if (event == ftxui::Event::ArrowRight) {
    move_column_selection(1);
    return true;
  }
  if (event == ftxui::Event::PageUp) {
    change_page(-1);
    return true;
  }
  if (event == ftxui::Event::PageDown) {
    change_page(1);
    return true;
  }
  if (event == ftxui::Event::Home) {
    selected_row_ = 0;
    return true;
  }
  if (event == ftxui::Event::End) {
    selected_row_ = static_cast<int>(page_.rows.size()) - 1;
    return true;
  }
  if (event == ftxui::Event::ArrowLeftCtrl) {
    scroll_columns(-visible_column_count(page_));
    return true;
  }
  if (event == ftxui::Event::ArrowRightCtrl) {
    scroll_columns(visible_column_count(page_));
    return true;
  }
  if (event == ftxui::Event::ArrowUpCtrl) {
    goto_first_or_last_page(false);
    return true;
  }
  if (event == ftxui::Event::ArrowDownCtrl) {
    goto_first_or_last_page(true);
    return true;
  }
  if (event.is_character() && event.input() == "s") {
    cycle_sort();
    return true;
  }
  if (event.is_character() && event.input() == "[") {
    change_page_size(-1);
    return true;
  }
  if (event.is_character() && event.input() == "]") {
    change_page_size(1);
    return true;
  }
  // Editing keys.
  if (event == ftxui::Event::Delete || (event.is_character() && event.input() == "d")) {
    delete_selected_row();
    return true;
  }
  if (event.is_character() && event.input() == "n") {
    insert_row();
    return true;
  }
  if (event == ftxui::Event::F4) {
    edit_selected_cell();
    return true;
  }
  if (event == ftxui::Event::F7) {
    export_source_is_query_ = false;
    open_export_menu();
    return true;
  }
  if (event.is_character() && event.input() == "p") {
    open_prompt(PromptMode::ImportCsv, "CSV file to import into " + current_table(),
                std::string{std::filesystem::current_path().string() + "/import.csv"});
    return true;
  }
  return true;
}

bool App::handle_event(const ftxui::Event& event, ftxui::App& screen) {
  dispatch_event(event);
  // A single exit check for every event: the confirmation dialog decides inside
  // `dispatch_event`, so it needs the same check as the quit keys.
  maybe_exit(screen);
  return true;
}

bool App::dispatch_event(const ftxui::Event& event) {
  if (event == ftxui::Event::F10) {
    request_exit();
    return true;
  }
  // Ctrl+C (delivered as a custom event while the terminal is in raw mode)
  // follows the same guarded path as the quit key.
  if (event == ftxui::Event::Custom && event.input() == "\x03") {
    request_exit();
    return true;
  }
  if (event == ftxui::Event::F1) {
    overlay_ = overlay_ == Overlay::Help ? Overlay::None : Overlay::Help;
    help_scroll_ = 0;
    return true;
  }
  if (overlay_ == Overlay::Help) {
    // Scrolling is what the arrow keys do while the help is open; anything else
    // closes it, as the footer says.
    if (event == ftxui::Event::ArrowUp) {
      help_scroll_ = std::max(0, help_scroll_ - 1);
    } else if (event == ftxui::Event::ArrowDown) {
      help_scroll_ += 1;
    } else if (event == ftxui::Event::PageUp) {
      help_scroll_ = std::max(0, help_scroll_ - std::max(1, term_height_ - 5));
    } else if (event == ftxui::Event::PageDown) {
      help_scroll_ += std::max(1, term_height_ - 5);
    } else if (event == ftxui::Event::Home) {
      help_scroll_ = 0;
    } else if (event == ftxui::Event::End) {
      help_scroll_ = std::numeric_limits<int>::max();
    } else {
      overlay_ = Overlay::None;
      help_scroll_ = 0;
    }
    return true;
  }
  if (overlay_ == Overlay::History) return handle_history_event(event);
  if (overlay_ == Overlay::Filter) return handle_filter_event(event);
  if (overlay_ == Overlay::Prompt) return handle_prompt_event(event);
  if (overlay_ == Overlay::Confirm) return handle_confirm_event(event);
  if (overlay_ == Overlay::Export) return handle_export_event(event);

  if (event == ftxui::Event::CtrlS) {
    commit_changes();
    return true;
  }
  if (event == ftxui::Event::CtrlZ) {
    ask_confirm("Roll back all pending changes?", ConfirmAction::RollbackChanges);
    return true;
  }

  if (event == ftxui::Event::CtrlF) {
    filter_buffer_.set(filter_applied_);
    overlay_ = Overlay::Filter;
    return true;
  }
  if (event == ftxui::Event::F2) {
    view_ = view_ == View::Editor ? View::Browser : View::Editor;
    set_status("");
    return true;
  }
  if (event == ftxui::Event::F5) {
    refresh_objects();
    if (has_selection()) {
      select_object(static_cast<std::size_t>(selected_object_));
      if (view_ == View::Schema) load_schema();
    }
    set_status("Refreshed");
    return true;
  }
  if (event == ftxui::Event::F9) {
    if (view_ == View::DatabaseInfo) {
      view_ = View::Browser;
      set_status("");
    } else {
      load_database_info();
    }
    return true;
  }
  if (overlay_ == Overlay::Inspect &&
      (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown ||
       event == ftxui::Event::PageUp || event == ftxui::Event::PageDown)) {
    // The inspector stays modal, but a long value has to be readable: the arrow
    // keys scroll it instead of moving the selection behind it.
    const int step = event == ftxui::Event::PageUp || event == ftxui::Event::PageDown
                         ? std::max(1, term_height_ - 5)
                         : 1;
    if (event == ftxui::Event::ArrowUp || event == ftxui::Event::PageUp) {
      inspector_scroll_ = std::max(0, inspector_scroll_ - step);
    } else {
      inspector_scroll_ += step;
    }
    return true;
  }
  if (event == ftxui::Event::Escape) {
    if (overlay_ == Overlay::Inspect) {
      overlay_ = Overlay::None;
      return true;
    }
    // Escape leaves the focused pane first: leaving the whole SQL view because
    // the results pane had the keys would be a surprise.
    if (view_ == View::Editor && query_pane_focused_) {
      query_pane_focused_ = false;
      set_status("SQL editor focused");
      return true;
    }
    if (view_ != View::Browser) {
      view_ = View::Browser;
      set_status("");
    } else {
      set_status("");
    }
    return true;
  }
  if (event == ftxui::Event::q && active_panel_ == Panel::Structure &&
      view_ == View::Browser) {
    request_exit();
    return true;
  }

  if (view_ == View::Schema) return handle_schema_event(event);
  if (view_ == View::Editor) return handle_editor_event(event);
  return handle_browser_event(event);
}

int App::run() {
  auto screen = ftxui::ScreenInteractive::Fullscreen();

  auto renderer = ftxui::Renderer([this, &screen] {
    term_width_ = screen.dimx();
    term_height_ = screen.dimy();

    // The help screen takes over the whole frame so that it is never clipped.
    if (overlay_ == Overlay::Help) return render_help();

    Elements body;
    if (view_ == View::Editor) {
      body.push_back(render_editor());
    } else if (view_ == View::Schema) {
      body.push_back(render_schema());
    } else if (view_ == View::DatabaseInfo) {
      body.push_back(render_database_info());
    } else {
      body.push_back(
          ftxui::hbox({render_sidebar(), ftxui::separator(), render_browser()}) | ftxui::flex);
    }
    if (overlay_ == Overlay::Filter) body.push_back(render_filter_prompt());
    if (overlay_ == Overlay::Prompt) body.push_back(render_prompt());

    Elements frame = std::move(body);
    frame.push_back(render_status_bar());
    Element content = ftxui::vbox(std::move(frame));

    // Overlays are drawn on top of the frame.
    if (overlay_ == Overlay::History) return ftxui::dbox({content, render_history_overlay()});
    if (overlay_ == Overlay::Confirm) return ftxui::dbox({content, render_confirm()});
    if (overlay_ == Overlay::Export) return ftxui::dbox({content, render_export_menu()});
    if (overlay_ == Overlay::Inspect) return ftxui::dbox({content, render_inspector()});
    return content;
  });

  auto root = ftxui::CatchEvent(
      std::move(renderer), [this, &screen](const ftxui::Event& event) {
        return handle_event(event, screen);
      });

  screen.Loop(std::move(root));
  return 0;
}

}  // namespace dbexplorer::ui
