#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/models/schema.hpp"
#include "dbexplorer/ui/table_layout.hpp"
#include "dbexplorer/services/data_editor.hpp"
#include "dbexplorer/services/database_service.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/query_history.hpp"
#include "dbexplorer/services/query_service.hpp"
#include "dbexplorer/services/schema_cache.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/services/sql_statements.hpp"
#include "dbexplorer/services/table_data_service.hpp"
#include "dbexplorer/services/text_buffer.hpp"

namespace ftxui {
class App;
}

namespace dbexplorer::ui {

// Which pane receives the keyboard input.
enum class Panel { Structure, Data };

// Content shown in the main area.
enum class View { Browser, Schema, Editor, DatabaseInfo };

// Modal state layered on top of the main view.
enum class Overlay { None, Help, Filter, History, Prompt, Confirm, Export, Inspect };

// What a text prompt is collecting.
enum class PromptMode { None, Filter, EditCell, ImportCsv, ExportTarget };

// What a confirmation dialog decides.
enum class ConfirmAction { DeleteRow, QuitWithPendingChanges, RollbackChanges, OverwriteExport };

// Top level application object: owns the database connection, the inspection
// services and all view state.
class App {
 public:
  App(std::filesystem::path database_path, bool read_only = false);
  ~App();

  App(const App&) = delete;
  App& operator=(const App&) = delete;

  // Opens the database and runs the terminal UI until the user quits.
  [[nodiscard]] int run();

  // Keyboard entry point shared by the screen loop and the keyboard tests: one
  // key press goes through exactly the same dispatch, so tests exercise the real
  // routing, overlays included.
  void press(const ftxui::Event& event) { dispatch_event(event); }
  // Test seam: the screen loop learns the size from the terminal, tests set it.
  void set_terminal_size(int width, int height);

  // Read-only snapshot for assertions. Copying the state out is deliberate: the
  // internals stay private.
  struct UiSnapshot {
    View view = View::Browser;
    Overlay overlay = Overlay::None;
    std::string status;
    std::string sql_text;
    // Text of an open prompt, so a test can clear a suggested path.
    std::string prompt_text;
    bool query_executed = false;
    bool query_pane_focused = false;
    int query_selected_row = 0;
    int query_selected_column = 0;
    int query_column_offset = 0;
    std::vector<std::string> query_columns;
    std::size_t query_rows = 0;
    long long query_changes = 0;
    std::vector<std::string> query_errors;
    std::string query_truncation_notice;
    // Help overlay state, so a test can check that it scrolls on a small screen.
    bool help_open = false;
    int help_scroll = 0;
    // Column window the results pane would draw, in terminal cells.
    int query_first_visible_column = 0;
    int query_visible_columns = 0;
    // Object list as the browser shows it, to check DDL refreshes it.
    std::vector<std::string> object_names;
  };
  [[nodiscard]] UiSnapshot snapshot() const;

 private:
  // --- data loading ------------------------------------------------------
  void refresh_objects();
  void reload_page();
  void select_object(std::size_t index);
  void load_schema();

  // --- navigation --------------------------------------------------------
  void move_object_selection(int delta);
  void move_row_selection(int delta);
  void move_column_selection(int delta);
  // Number of columns that fit the terminal right now (sideways paging step).
  [[nodiscard]] int visible_column_count(const services::PageResult& data) const;
  void scroll_columns(int delta);
  void change_page(int delta);
  void goto_first_or_last_page(bool last);
  void cycle_sort();
  void change_page_size(int delta);
  void apply_filter();

  // --- data editing ------------------------------------------------------
  void edit_selected_cell();
  void insert_row();
  void delete_selected_row();
  void commit_changes();
  void rollback_changes();
  // Asks for confirmation when work is pending, otherwise ends the run. The
  // screen is only exited once the pending work has actually been saved or
  // discarded, so a failed commit keeps the session alive.
  void request_exit();
  void maybe_exit(ftxui::App& screen);
  [[nodiscard]] bool exit_confirmed() const noexcept { return exit_confirmed_; }
  [[nodiscard]] bool editing_allowed() const;
  bool exit_confirmed_ = false;
  bool read_only_ = false;
  [[nodiscard]] std::string current_table() const;

  void load_database_info();
  void inspect_selected_value();
  [[nodiscard]] bool selection_is_data_bearing() const;

  // --- export / import ---------------------------------------------------
  void open_export_menu();
  void run_export(int selection);
  void import_csv(const std::filesystem::path& source);

  void open_prompt(PromptMode mode, std::string label, std::string initial);
  void submit_prompt();
  void ask_confirm(std::string message, ConfirmAction action);
  // Exports one selection to `target`, asking before replacing an existing file.
  void run_export_to(const std::filesystem::path& target, int selection,
                     const services::ExportOptions& options);
  // Relists objects after a script ran, so DDL is reflected immediately.
  void refresh_objects_after_script();
  void submit_confirm(bool accept);

  // --- status ------------------------------------------------------------
  void set_status(std::string message);
  [[nodiscard]] std::string status_text() const;
  [[nodiscard]] bool has_selection() const;

  // --- rendering ---------------------------------------------------------
  [[nodiscard]] ftxui::Element render_sidebar() const;
  [[nodiscard]] ftxui::Element render_browser() const;
  // Const: everything it draws comes from the schema cache, so a repaint costs no
  // queries. The scroll clamp updates mutable state only.
  [[nodiscard]] ftxui::Element render_schema() const;
  [[nodiscard]] ftxui::Element render_editor() const;
  [[nodiscard]] ftxui::Element render_history_overlay() const;
  // Per-statement report for scripts: which statements ran, which changed rows
  // and which failed, instead of a single aggregate count.
  [[nodiscard]] ftxui::Element render_statement_report() const;
  // Shared grid renderer used by both the table view and query results.
  // `column_offset` is passed in rather than read from the member so that the
  // header and the rows of a grid always scroll by the same amount: reading the
  // member here once misaligned headers and values after Ctrl+Right.
  [[nodiscard]] ftxui::Element render_grid(
      const services::PageResult& data, const std::string& title, int selected_row,
      int selected_column, const std::optional<std::string>& sort_column,
      services::SortDirection sort_direction, bool focused, int column_offset) const;
  [[nodiscard]] ftxui::Element render_help() const;
  [[nodiscard]] ftxui::Element render_filter_prompt() const;
  [[nodiscard]] ftxui::Element render_prompt() const;
  [[nodiscard]] ftxui::Element render_confirm() const;
  [[nodiscard]] ftxui::Element render_database_info() const;
  [[nodiscard]] ftxui::Element render_inspector() const;
  [[nodiscard]] ftxui::Element render_export_menu() const;
  [[nodiscard]] ftxui::Element render_status_bar() const;
  [[nodiscard]] ftxui::Element render_grid_header(
      const services::PageResult& data, const std::vector<std::size_t>& widths,
      const std::optional<std::string>& sort_column,
      services::SortDirection sort_direction, int selected_column, int first_column,
      int last_column) const;
  [[nodiscard]] ftxui::Element render_grid_row(
      const services::PageResult& data, const std::vector<std::size_t>& widths,
      std::size_t row_index, long long first_row_number, int selected_row,
      int selected_column, bool highlight_column, int first_column, int last_column) const;
  [[nodiscard]] std::vector<std::size_t> compute_column_widths(
      const services::PageResult& data) const;
  [[nodiscard]] std::size_t grid_available_cells() const;
  // Which columns fit, and how wide each one is, in terminal cells.
  [[nodiscard]] table_layout::ColumnPlan grid_plan(const services::PageResult& data,
                                                   int selected_column, int column_offset) const;

  // --- keyboard ----------------------------------------------------------
  // Handles one key and then decides whether the run may end. Split so that
  // every event path - including the confirmation dialog - reaches the exit
  // check exactly once.
  bool handle_event(const ftxui::Event& event, ftxui::App& screen);
  bool dispatch_event(const ftxui::Event& event);
  bool handle_filter_event(const ftxui::Event& event);
  bool handle_browser_event(const ftxui::Event& event);
  bool handle_schema_event(const ftxui::Event& event);
  bool handle_editor_event(const ftxui::Event& event);
  bool handle_history_event(const ftxui::Event& event);
  bool handle_prompt_event(const ftxui::Event& event);
  bool handle_confirm_event(const ftxui::Event& event);
  bool handle_export_event(const ftxui::Event& event);
  bool handle_database_info_event(const ftxui::Event& event);

  std::unique_ptr<database::Database> database_;
  std::unique_ptr<services::SchemaService> schema_service_;
  // Memoised metadata: rendering must never query, and navigating a table must
  // not re-measure it every time.
  std::unique_ptr<services::SchemaCache> schema_cache_;
  std::unique_ptr<services::TableDataService> table_data_;
  std::unique_ptr<services::DataEditor> editor_;
  std::unique_ptr<services::ExportService> export_service_;
  std::unique_ptr<services::DatabaseService> database_service_;

  std::vector<models::ObjectInfo> objects_;
  int selected_object_ = -1;

  services::PageResult page_;
  long long current_page_ = 0;
  std::vector<long long> page_sizes_ = {25, 50, 100, 250, 500};
  std::size_t page_size_index_ = 1;
  int selected_row_ = 0;
  int selected_column_ = 0;
  // First column shown when the grid is wider than the terminal.
  int column_offset_ = 0;

  std::optional<std::string> sort_column_;
  services::SortDirection sort_direction_ = services::SortDirection::Ascending;
  std::string filter_applied_;
  services::TextBuffer filter_buffer_;

  // SQL editor state.
  void execute_query();
  // EXPLAIN QUERY PLAN for the first statement of the editor buffer.
  void explain_first_statement();
  // Navigation and inspection of the query result pane. Returns false when the
  // key belongs to the SQL editor instead.
  bool handle_query_result_event(const ftxui::Event& event);
  void move_query_selection(int delta_row, int delta_column);
  void scroll_query_columns(int delta);
  // Applies a freshly executed statement to the results pane, resetting its own
  // selection state (a new result set must not keep an old cursor position).
  void apply_query_result(const services::PageResult& result, const std::string& status);
  // The page the F7 export acts on: the query results when they are the focused
  // source, the table page otherwise.
  const services::PageResult& export_source() const;
  // Refuses SQL and CSV work while the grid edit transaction is open, so that
  // one feature can never commit or discard another one's pending edits.
  [[nodiscard]] bool grid_transaction_blocks(const char* operation);
  void insert_at_cursor(std::string text);
  void erase_at_cursor();
  void move_cursor(int delta);
  void move_cursor_line(int delta);
  [[nodiscard]] std::size_t cursor_line() const;
  [[nodiscard]] std::size_t cursor_column() const;
  void load_history_entry(std::size_t index);
  // Column list of the current page, used to resolve row identities.
  [[nodiscard]] std::vector<std::string> page_columns() const;

  std::unique_ptr<services::QueryService> query_service_;
  std::unique_ptr<services::QueryHistory> history_;
  services::TextBuffer sql_buffer_;
  services::PageResult query_result_;
  bool query_executed_ = false;
  std::vector<std::string> query_errors_;
  // Per-statement report of the last script, so the UI can say what ran.
  std::vector<services::StatementOutcome> query_statements_;
  // Empty unless a result set was cut short by the retention budget; shown next
  // to the results so a truncated view is never mistaken for the whole answer.
  std::string query_truncation_notice_;
  std::size_t query_attempted_ = 0;
  // Continuing past the first error is an explicit, visible choice.
  bool query_continue_on_error_ = false;
  long long query_changes_ = 0;
  std::size_t query_statement_count_ = 0;
  double query_elapsed_ms_ = 0.0;

  // Query results have their own selection, scroll and column window: sharing
  // the browser's state made the two views fight over one cursor.
  int query_selected_row_ = 0;
  int query_selected_column_ = 0;
  int query_column_offset_ = 0;
  // True while the results pane (not the SQL editor) has the keyboard.
  bool query_pane_focused_ = false;
  int history_selection_ = 0;

  // Definition of the selected index or trigger (data-free objects).
  std::string object_definition_;
  services::DatabaseStatistics database_stats_;
  bool database_info_loaded_ = false;
  std::string inspector_text_;
  // Scroll positions of the two text overlays; render is const, so they are
  // mutable the same way the schema pane's is.
  mutable int help_scroll_ = 0;
  mutable int inspector_scroll_ = 0;

  models::TableSchema table_schema_;
  bool schema_loaded_ = false;
  // Updated while rendering so the scroll position can be clamped to the
  // content; rendering itself performs no queries.
  mutable int schema_scroll_ = 0;
  mutable int schema_line_count_ = 0;

  // Editing / prompt state.
  std::optional<services::RowIdentity> row_identity_;
  // Identity captured when a destructive dialog was opened: the dialog acts on
  // that row even if the page is refreshed underneath it.
  // The export the user just confirmed overwriting, replayed with permission.
  std::optional<std::filesystem::path> pending_export_target_;
  // True when the export menu was opened for the SQL result rather than the grid.
  bool export_source_is_query_ = false;
  std::optional<services::RowIdentity> pending_identity_;
  std::vector<database::SqlValue> pending_delete_keys_;
  services::TextBuffer prompt_buffer_;
  std::string prompt_label_;
  PromptMode prompt_mode_ = PromptMode::None;
  std::string confirm_message_;
  ConfirmAction confirm_action_ = ConfirmAction::DeleteRow;
  int export_selection_ = 0;

  Panel active_panel_ = Panel::Data;
  View view_ = View::Browser;
  Overlay overlay_ = Overlay::None;
  std::string status_message_;

  // Terminal geometry, refreshed at the beginning of every frame.
  int term_width_ = 100;
  int term_height_ = 30;
};

}  // namespace dbexplorer::ui
