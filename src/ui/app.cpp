// The application controller: state, loading, navigation and the guarded exit.
//
// `App` is one object but not one file. Drawing lives in `app_render_*.cpp`, the
// write side of the edit session in `app_editor_session.cpp` and the key routing
// in `app_keys.cpp`; this file keeps what holds the state and what decides what
// the next state is. Every unit is a set of `App` member functions, so the state
// stays in one declaration (`include/dbexplorer/ui/app.hpp`) and no unit can see
// another's internals.
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "app_internal.hpp"
#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::ui {


App::App(std::filesystem::path database_path, bool read_only,
         std::optional<std::filesystem::path> history_path)
    : read_only_(read_only) {
  database_ = database::make_sqlite_database();
  // Every statement this connection runs or compiles is reported here, so a frame
  // that reaches the database is visible instead of only a cache miss being.
  database_->set_activity_observer(&render_probe_);
  schema_service_ = std::make_unique<services::SchemaService>(*database_);
  schema_cache_ = std::make_unique<services::SchemaCache>(*schema_service_);
  table_data_ = std::make_unique<services::TableDataService>(*database_, schema_cache_.get());
  editor_ = std::make_unique<services::DataEditor>(*database_, *schema_service_);
  database_service_ = std::make_unique<services::DatabaseService>(*database_);
  history_ = std::make_unique<services::QueryHistory>(
      history_path.value_or(services::QueryHistory::default_path()));
  history_->load();
  const std::string history_problem = history_->last_error();
  history_notice_ = history_problem;

  database_->open(database_path, read_only);

  // One dedicated worker per long-operation class (T18). Each owns its thread
  // and its own connection to this database; the main connection above is never
  // handed to a worker, and no worker connection is touched from this thread.
  main_thread_id_ = std::this_thread::get_id();
  worker_database_path_ = database_path;
  worker_read_only_ = read_only;
  // The mailbox every worker result travels through. It is shared with every
  // submitted task and retired before this app starts to be destroyed, so a
  // worker that overruns its shutdown deadline can still deliver -- into a
  // mailbox that discards it -- and never into this app. See app_background.cpp.
  mailbox_ = std::make_shared<Mailbox>();
  mailbox_->record = std::make_shared<BackgroundDeliveryRecord>();
  sql_worker_ = std::make_unique<BackgroundWorker>("sql", database_path, read_only);
  transfer_worker_ = std::make_unique<BackgroundWorker>("transfer", database_path, read_only);
  check_worker_ = std::make_unique<BackgroundWorker>("check", database_path, read_only);

  refresh_objects();
  if (!objects_.empty()) select_object(0);
  if (!history_problem.empty()) status_message_ = history_problem;
}


App::~App() {
  // Cleanup must not throw: an exception escaping a destructor is a
  // termination. `shutdown_background_workers()` retires the mailbox first, so
  // from its very first statement no worker -- joined or detached, on any path
  // -- can hand a result to this app or read anything it owns; then the workers
  // are cancelled and joined, so normally no operation is inside a connection
  // when the session below is torn down. A task that ignored cancellation past
  // the bounded settle deadline keeps running on its own thread, and the only
  // thing it can still reach is state it owns.
  try {
    shutdown_background_workers();
  } catch (...) {
  }
  // A transaction left open by an unexpected exit would hold a write lock;
  // roll it back explicitly instead of relying on process teardown.
  if (editor_ != nullptr) {
    try {
      editor_->discard_pending();
    } catch (...) {
    }
  }
}

// --- state helpers ---------------------------------------------------------

void App::set_status(std::string message) { status_message_ = std::move(message); }

void App::note_history_problem() {
  history_notice_ = history_->last_error();
  if (!history_notice_.empty()) status_message_ = history_notice_;
}


bool App::has_selection() const {
  return selected_object_ >= 0 &&
         static_cast<std::size_t>(selected_object_) < objects_.size();
}


std::string App::status_text() const {
  // The message goes first so that errors stay visible even on narrow
  // terminals; the details follow behind it.
  std::string text = " " + database_->path().filename().string() +
                     (read_only_ ? " (read-only)" : "") + "  |  " + status_message_;
  if (!history_notice_.empty()) text += "  |  ! " + history_notice_;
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
    if (editor_ != nullptr && !editor_->in_transaction() && connection_transaction_open_) {
      // The connection holds a transaction that this session does not own, so it
      // is shown as it is instead of being silently ignored.
      text += "connection: transaction open, not owned by the grid editor  |  ";
    }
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

std::size_t App::find_object(const std::string& name, models::ObjectKind kind) const {
  for (std::size_t i = 0; i < objects_.size(); ++i) {
    if (objects_[i].name == name && objects_[i].kind == kind) return i;
  }
  return objects_.size();
}


void App::clear_browser_selection(const std::string& reason) {
  // One transition: nothing keeps pointing at the object that is gone. The
  // filter *text* stays in its buffer so it can be re-applied, but the applied
  // filter goes with the page it was applied to.
  selected_object_ = -1;
  page_ = services::PageResult{};
  row_identity_.reset();
  table_schema_ = models::TableSchema{};
  schema_loaded_ = false;
  schema_scroll_ = 0;
  schema_line_count_ = 0;
  object_definition_.clear();
  inspector_text_.clear();
  current_page_ = 0;
  selected_row_ = 0;
  selected_column_ = 0;
  column_offset_ = 0;
  sort_column_.reset();
  filter_applied_.clear();
  if (!reason.empty()) set_status(reason);
}


void App::rebind_browser(std::size_t index) {
  if (index >= objects_.size()) return;
  const auto& object = objects_[index];
  // A sort column or an applied filter that the relisted object cannot support
  // would silently change the meaning of the page, so it is dropped with a note.
  bool dropped_sort = false;
  if (sort_column_.has_value()) {
    const std::string wanted = *sort_column_;
    bool present = false;
    try {
      const auto schema = schema_cache_->describe(object.name);
      present = std::any_of(schema.columns.begin(), schema.columns.end(),
                            [&](const models::ColumnInfo& column) { return column.name == wanted; });
    } catch (const database::DatabaseError&) {
      present = false;
    }
    if (!present) {
      sort_column_.reset();
      dropped_sort = true;
    }
  }
  const bool had_filter = !filter_applied_.empty();
  selected_object_ = static_cast<int>(index);
  // select_object() resets page, key, selection, schema scroll and definition
  // together and reloads them for the object now at this index.
  select_object(index);
  if (dropped_sort || had_filter) {
    set_status(object.name + " does not support the previous sort/filter view; the page was "
                                  "reloaded without them");
  }
}


void App::refresh_objects() {
  // An explicit refresh (F5) is the user asking for fresh metadata. What was
  // displayed is captured first: the index it had may belong to another object
  // after the list changes.
  const std::size_t previous_index =
      selected_object_ >= 0 &&
              static_cast<std::size_t>(selected_object_) < objects_.size()
          ? static_cast<std::size_t>(selected_object_)
          : objects_.size();
  const bool had_selection = previous_index < objects_.size();
  const std::string previous_name = had_selection ? objects_[previous_index].name : std::string{};
  const models::ObjectKind previous_kind =
      had_selection ? objects_[previous_index].kind : models::ObjectKind::Table;
  schema_cache_->invalidate();
  objects_ = schema_cache_->objects();
  schema_loaded_ = false;
  if (objects_.empty()) {
    clear_browser_selection("");
    return;
  }
  if (!had_selection) {
    // Same policy as the post-script relist: the first object is selected and
    // fully bound, not merely indexed.
    rebind_browser(0);
    return;
  }
  const auto found = find_object(previous_name, previous_kind);
  if (found == objects_.size()) {
    clear_browser_selection(previous_name + " is no longer in the database; select an object to "
                                              "browse it");
    return;
  }
  rebind_browser(found);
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
    sync_connection_transaction_state();
    return;
  }

  services::PageRequest request;
  request.table = objects_[static_cast<std::size_t>(selected_object_)].name;
  request.page = current_page_;
  request.page_size = page_sizes_[page_size_index_];
  request.sort_column = sort_column_;
  request.sort_direction = sort_direction_;
  request.filter = filter_applied_;
  // Neither count is re-measured on every navigation. Without a filter the total
  // is cached per table; with one it is cached per table *and* filter text, which
  // is what makes paging through a filtered result cheap. Both are dropped when
  // something writes, so the number on screen cannot go stale after an edit.
  if (filter_applied_.empty()) {
    request.known_total_rows = schema_cache_->row_count(request.table);
  } else if (const auto memoised = schema_cache_->memoised_row_count(request.table, filter_applied_)) {
    request.known_total_rows = *memoised;
  } else {
    const long long measured = table_data_->count_rows(request.table, filter_applied_);
    schema_cache_->remember_row_count(request.table, filter_applied_, measured);
    request.known_total_rows = measured;
  }
  try {
    page_ = table_data_->fetch_page(request);
    selected_row_ =
        std::clamp(selected_row_, 0, std::max<int>(0, static_cast<int>(page_.rows.size()) - 1));
    selected_column_ =
        std::clamp(selected_column_, 0, std::max<int>(0, static_cast<int>(page_.columns.size()) - 1));
    if (!page_.order_is_stable) {
      // The pages are readable but not total: say so rather than letting the
      // user believe a row cannot move between pages.
      set_status(sort_column_.has_value()
                     ? "Sorted, but this object has no unique key to tie equal "
                       "values together, so pages can repeat or skip rows"
                     : "This object has no unique key, so its rows have no "
                       "guaranteed order and pages can repeat or skip rows");
    } else {
      set_status("");
    }
  } catch (const database::DatabaseError& error) {
    page_ = services::PageResult{};
    set_status(std::string{"Error: "} + error.what());
  }
  sync_connection_transaction_state();
}

void App::sync_connection_transaction_state() {
  // Two connections can hold a transaction since T18: the main connection,
  // where the grid editor's own session lives, and the SQL worker's connection,
  // where script sessions live. The worker's state is cached by the results
  // applied on this thread; it is never read from the connection here.
  connection_transaction_open_ =
      (database_ != nullptr && database_->in_transaction()) || sql_session_transaction_open_;
}


void App::load_schema() {
  if (!has_selection()) return;
  try {
    const std::string name = objects_[static_cast<std::size_t>(selected_object_)].name;
    table_schema_ = schema_cache_->describe(name);
    // Indexes and triggers are part of the schema the user is looking at, so they
    // are loaded here rather than on the first frame that draws them: a render
    // that queries is a render that can stall on a slow disk or a locked
    // database. Loading them with the rest of the schema also means a table with
    // no indexes costs the same as one with many.
    // Both are cache warm-ups for the schema view's renderers, which read them
    // from the cache instead of querying. The references are deliberately not
    // held: they would dangle after an invalidation.
    [[maybe_unused]] const auto& indexes = schema_cache_->indexes_for(name);
    [[maybe_unused]] const auto& triggers = schema_cache_->triggers_for(name);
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


App::UiSnapshot App::snapshot() const {
  UiSnapshot state;
  state.view = view_;
  state.history_notice = history_notice_;
  state.history_overlay_notice =
      overlay_ == Overlay::History ? history_notice_ : std::string{};
  state.status_line = status_text();
  state.overlay = overlay_;
  state.status = status_message_;
  // Instrumentation at the App boundary: a test can watch these instead of
  // trusting that drawing the screen queries nothing.
  state.cache_misses = schema_cache_->misses();
  state.cache_hits = schema_cache_->hits();
  if (database_info_loaded_) {
    state.info_integrity = database_stats_.integrity;
    state.info_row_counts_measured = database_stats_.row_counts_measured;
    state.info_integrity_checked = database_stats_.integrity_checked;
  }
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
  {
    // The grid, from the plan `render_grid` would use. The row window follows the
    // selection exactly as the renderer computes it, so a test can check that the
    // selected row is inside the window it claims is drawn.
    const auto plan = grid_plan(page_, selected_column_, column_offset_, true);
    state.grid_first_visible_column = static_cast<int>(plan.first_column);
    state.grid_visible_columns = static_cast<int>(plan.widths.size());
    state.grid_selected_column = selected_column_;
    state.grid_selected_row = selected_row_;
    state.grid_column_widths = planned_column_widths(page_, true);
    const int visible = std::max(1, term_height_ - kChromeHeight);
    state.grid_visible_rows = visible;
    state.grid_first_visible_row =
        selected_row_ >= visible ? selected_row_ - visible + 1 : 0;
  }
  for (const auto& object : objects_) state.object_names.push_back(object.name);
  state.selected_table = current_table();
  state.row_identity_table = row_identity_.has_value() ? row_identity_->table : std::string{};
  for (const auto& column : page_.columns) state.page_columns.push_back(column.name);
  state.page_rows = page_.rows.size();
  state.page_total_rows = page_.total_rows;
  state.sort_column = sort_column_.value_or(std::string{});
  state.filter_applied = filter_applied_;
  state.pending_changes = editor_ != nullptr ? editor_->pending_count() : 0;
  state.session_open = editor_ != nullptr && editor_->in_transaction();
  state.connection_transaction_open = connection_transaction_open_;
  // The visible busy state: which worker, if any, is running an operation.
  for (const auto* worker : {sql_worker_.get(), transfer_worker_.get(), check_worker_.get()}) {
    if (worker != nullptr && worker->busy()) {
      state.background_busy = true;
      state.busy_worker = worker->name();
      break;
    }
  }
  state.editor_owns_transaction = state.session_open;
  state.exit_pending = exit_pending_request_;
  state.exit_requested = exit_requested_;
  switch (confirm_action_) {
    case ConfirmAction::DeleteRow: state.confirm_action = "DeleteRow"; break;
    case ConfirmAction::QuitWithPendingChanges: state.confirm_action = "QuitWithPendingChanges"; break;
    case ConfirmAction::RollbackChanges: state.confirm_action = "RollbackChanges"; break;
    case ConfirmAction::OverwriteExport: state.confirm_action = "OverwriteExport"; break;
    case ConfirmAction::QuitWithOpenTransaction: state.confirm_action = "QuitWithOpenTransaction"; break;
    case ConfirmAction::RollbackOpenTransaction: state.confirm_action = "RollbackOpenTransaction"; break;
  }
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
std::string App::refresh_objects_after_script() {
  // Capture what is displayed before the list changes: DDL can remove it, or
  // leave another object sitting at the same sidebar index. The capture reads
  // the list that `selected_object_` was resolved against, so an index the new
  // list can no longer reach is still recognised as a former selection.
  const std::size_t previous_index =
      selected_object_ >= 0 &&
              static_cast<std::size_t>(selected_object_) < objects_.size()
          ? static_cast<std::size_t>(selected_object_)
          : objects_.size();
  const bool had_selection = previous_index < objects_.size();
  const std::string previous_name = had_selection ? objects_[previous_index].name : std::string{};
  const models::ObjectKind previous_kind =
      had_selection ? objects_[previous_index].kind : models::ObjectKind::Table;
  std::vector<models::ObjectInfo> relisted;
  try {
    schema_cache_->invalidate();
    relisted = schema_cache_->objects();
  } catch (const database::DatabaseError&) {
    // Leaving the previous list in place is harmless; the next navigation
    // refreshes it anyway.
    return std::string{};
  }
  objects_ = std::move(relisted);
  if (objects_.empty()) {
    clear_browser_selection("The database has no objects left");
    return "The database has no objects left";
  }
  if (!had_selection) {
    // Nothing was displayed, so nothing can be preserved: bind the whole
    // transition to the first object -- its page or definition, its schema and
    // its row identity -- instead of leaving a clamped index pointing at a page
    // that was never loaded. That stale zero-column page is what made an insert
    // fail with no columns to fill.
    rebind_browser(0);
    return status_message_;
  }
  const auto found = find_object(previous_name, previous_kind);
  if (found == objects_.size()) {
    // The displayed object is gone (dropped, or replaced by an object of another
    // kind). Showing an empty browser is honest; keeping the old page would bind
    // it to whatever now occupies this sidebar index.
    const std::string notice = previous_name +
                               " is no longer in the database; select an object to browse it";
    clear_browser_selection(notice);
    return notice;
  }
  rebind_browser(found);
  return status_message_;
}

// --- navigation ------------------------------------------------------------

void App::move_object_selection(int delta) {
  if (objects_.empty()) return;
  const int next = std::clamp(selected_object_ + delta, 0,
                              static_cast<int>(objects_.size()) - 1);
  if (next == selected_object_) return;
  select_object(static_cast<std::size_t>(next));
}


void App::arm_render_instrumentation(bool refuse) { render_probe_.arm(refuse); }
void App::disarm_render_instrumentation() { render_probe_.disarm(); }
bool App::render_instrumentation_armed() const noexcept { return render_probe_.armed(); }
std::size_t App::render_queries() const noexcept { return render_probe_.queries(); }
std::vector<RecordedQuery> App::render_query_records() const {
  return render_probe_.recorded_queries();
}
void App::reset_render_instrumentation() noexcept { render_probe_.reset(); }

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
  column_offset_ = static_cast<int>(grid_plan(page_, selected_column_, 0, true).first_column);
}

// How many columns fit right now; used as the page step for sideways scrolling.
int App::visible_column_count(const services::PageResult& data, bool manual_widths) const {
  const auto plan = grid_plan(data, selected_column_, column_offset_, manual_widths);
  return std::max(1, static_cast<int>(plan.widths.size()));
}

// --- manual column widths ----------------------------------------------------

void App::adjust_selected_column_width(int delta) {
  if (!has_selection() || page_.columns.empty()) return;
  if (selected_column_ < 0 ||
      static_cast<std::size_t>(selected_column_) >= page_.columns.size()) {
    return;
  }
  const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
  // The width being adjusted is the one in effect: the manual one if a key set
  // it, the natural one otherwise. Clamping happens here, once, so the planner
  // never sees a width the keys could not produce.
  const auto widths = planned_column_widths(page_, true);
  const long long current = static_cast<long long>(widths[static_cast<std::size_t>(selected_column_)]);
  const long long width = std::clamp(current + delta,
                                     static_cast<long long>(kMinColumnWidth),
                                     static_cast<long long>(kMaxColumnWidth));
  manual_widths_[manual_width_key(current_table(), column)] =
      static_cast<std::size_t>(width);
  set_status("Column '" + column + "' width: " + std::to_string(width) + " cells");
}

void App::reset_selected_column_width() {
  if (!has_selection() || page_.columns.empty()) return;
  if (selected_column_ < 0 ||
      static_cast<std::size_t>(selected_column_) >= page_.columns.size()) {
    return;
  }
  const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
  manual_widths_.erase(manual_width_key(current_table(), column));
  set_status("Column '" + column + "' back to its natural width");
}

void App::reset_all_column_widths() {
  manual_widths_.clear();
  set_status("All column widths back to natural");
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


void App::invalidate_counts_after_write(const std::string& table) {
  schema_cache_->invalidate_rows_after_write(table);
}


void App::invalidate_pending_write_counts() {
  // A copy: the session forgets its tables the moment it commits or rolls back.
  const std::vector<std::string> tables =
      editor_ != nullptr ? editor_->pending_tables() : std::vector<std::string>{};
  for (const auto& table : tables) invalidate_counts_after_write(table);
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


}  // namespace dbexplorer::ui
