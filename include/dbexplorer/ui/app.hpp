#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <functional>
#include <mutex>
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
#include "dbexplorer/ui/background_worker.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/query_history.hpp"
#include "dbexplorer/services/query_service.hpp"
#include "dbexplorer/services/schema_cache.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/services/sql_statements.hpp"
#include "dbexplorer/services/table_data_service.hpp"
#include "dbexplorer/services/text_buffer.hpp"
#include "dbexplorer/ui/render_probe.hpp"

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
enum class ConfirmAction {
  DeleteRow,
  QuitWithPendingChanges,
  // The connection holds a transaction the editor session does not own
  // (a script ran `BEGIN` without `COMMIT`). Quitting has to settle it.
  QuitWithOpenTransaction,
  RollbackOpenTransaction,
  RollbackChanges,
  OverwriteExport,
};

// What happened to the results a background worker posted, counted where the
// count cannot be destroyed with the app: inside the mailbox itself, which the
// workers share. The counters are the observable half of the shutdown
// guarantee -- a result that arrives after the app was retired is counted as
// dropped, never run -- so a test can assert on it after the app is gone.
class BackgroundDeliveryRecord {
 public:
  [[nodiscard]] std::size_t posted() const noexcept { return posted_.load(); }
  [[nodiscard]] std::size_t applied() const noexcept { return applied_.load(); }
  [[nodiscard]] std::size_t dropped() const noexcept { return dropped_.load(); }

  // Blocks until `dropped` reaches `count`, or `timeout` elapses (then false).
  // Test seam: the shutdown regression test has to observe a result that
  // arrives after the app is gone, and waiting on the counter is what turns
  // that observation into a fact instead of a race.
  bool wait_for_dropped(std::size_t count, std::chrono::milliseconds timeout);

  void note_posted() noexcept { posted_.fetch_add(1); }
  void note_applied(std::size_t count) noexcept { applied_.fetch_add(count); }
  // Publishes a drop and wakes anyone waiting for it. The mutex is held across
  // the increment and the notification, so a waiter that has already checked
  // the counter cannot miss the wake-up.
  void note_dropped(std::size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    dropped_.fetch_add(count);
    dropped_cv_.notify_all();
  }

 private:
  std::atomic<std::size_t> posted_{0};
  std::atomic<std::size_t> applied_{0};
  std::atomic<std::size_t> dropped_{0};
  std::mutex mutex_;
  std::condition_variable dropped_cv_;
};

// Top level application object: owns the database connection, the inspection
// services and all view state.
class App {
 public:
  // `history_path` overrides the user query-history file. Tests pass a temporary
  // path so running the suite never writes the real one; production uses the
  // default.
  App(std::filesystem::path database_path, bool read_only = false,
      std::optional<std::filesystem::path> history_path = std::nullopt);
  ~App();

  App(const App&) = delete;
  App& operator=(const App&) = delete;

  // Opens the database and runs the terminal UI until the user quits.
  [[nodiscard]] int run();

  // Keyboard entry point shared by the screen loop and the keyboard tests: one
  // key press goes through exactly the same dispatch, so tests exercise the real
  // routing, overlays included.
  // Feeds one event through the same path the screen uses, including the exit
  // check, so a test can observe quit semantics instead of guessing them.
  void press(const ftxui::Event& event) {
    dispatch_event(event);
    // A background result is only ever applied on the calling (main) thread.
    // Without a test gate the workers are expected to settle, so the drain is
    // a real barrier; with a gate armed the test holds a worker at a known
    // point and drains explicitly later instead.
    if (worker_gate_armed()) {
      apply_posted_results();
    } else {
      drain_background();
    }
    settle_exit();
  }
  // True once the app has been told to leave; sticky so a test can assert on it
  // after the event that caused it.
  [[nodiscard]] bool exit_requested() const noexcept { return exit_requested_; }
  // Test seam: the screen loop learns the size from the terminal, tests set it.
  void set_terminal_size(int width, int height);

  // --- the real frame, drawn offscreen -----------------------------------
  // The element tree the screen loop draws, and nothing else: `run()` composes
  // exactly this. Exposed so a frame can be produced without a terminal, instead
  // of a second renderer that only the tests would exercise.
  [[nodiscard]] ftxui::Element render_frame() const;
  // Sets the terminal geometry to `width`x`height`, draws that frame with
  // FTXUI's own rasterizer and returns the text a user would see. The draw is
  // instrumented: every database statement it reaches is counted in
  // `render_queries()`, so a frame that quietly queries is visible without the
  // caller having to remember to arm anything.
  [[nodiscard]] std::string render_frame_text(int width, int height);

  // --- render instrumentation --------------------------------------------
  // The probe is installed on the connection for the whole run and records only
  // while armed. `render_frame_text()` arms and disarms around its own draw; the
  // manual pair below is for checking that the operations *outside* a frame --
  // schema loading, an F5 refresh, a DDL relist -- are the ones that query.
  // `refuse` makes the first recorded statement throw `RenderQueryViolation`.
  void arm_render_instrumentation(bool refuse = false);
  void disarm_render_instrumentation();
  [[nodiscard]] bool render_instrumentation_armed() const noexcept;
  // Statements recorded since the last reset, however they were reached.
  [[nodiscard]] std::size_t render_queries() const noexcept;
  [[nodiscard]] std::vector<RecordedQuery> render_query_records() const;
  void reset_render_instrumentation() noexcept;

  // --- background operations (T18) ---------------------------------------
  // Long SQL, transfers and database checks run on dedicated worker owners:
  // one thread and one connection each, opened and closed on that thread. The
  // main thread never touches a worker connection; it submits work, cancels it
  // and applies the results posted back here, on the main thread.
  //
  // Test seams. A gate is a barrier run on a worker thread before a task's
  // work: it replaces timing guesses with an exact hold point. `drain_background`
  // waits for every worker to settle and applies everything posted; it throws
  // when a worker does not settle, which is a defect, not a wait.
  void set_worker_gate(std::function<void(const std::string&)> gate);
  [[nodiscard]] bool worker_gate_armed() const;
  void drain_background(int timeout_ms = 30000);
  // Cancels every busy operation and waits for it to settle. Returns false when
  // a worker ignored cancellation for the whole settle window.
  bool cancel_busy_operations();
  // Requests cancellation without waiting -- safe to call from a worker thread
  // (a progress hook does exactly this to stop a transfer at a known record).
  void request_cancellation();
  // True once any busy worker has been asked to stop. A gate hook can watch it
  // to release exactly when cancellation arrives, which keeps cancel-during-work
  // tests deterministic instead of timing-based.
  [[nodiscard]] bool cancellation_requested() const;
  [[nodiscard]] bool background_busy() const;
  // Test seams for deterministic worker tests: idle waits for the workers to
  // finish their current task without applying anything, and the last two
  // observe where results were applied.
  bool workers_idle(int timeout_ms);
  [[nodiscard]] std::thread::id last_result_apply_thread() const;
  // Hook called on the transferring thread after every row of an import/export,
  // so a test can cancel at an exact record instead of racing a sleep.
  void set_transfer_progress_hook(std::function<void(std::size_t)> hook);
  // Test seam, null in production, and installed only by tests: a null hook
  // leaves every path unchanged. Contract for an installed hook -- the four
  // bullets are requirements on the hook, not on the app:
  //
  // - Thread: it runs on the transferring worker thread, never on the main
  //   thread. It may call `request_cancellation()`, which is thread-safe, and
  //   nothing else that reaches app state; it must not touch the UI, apply a
  //   result or read main-thread data.
  // - Timing: after the transfer's work has returned -- past any COMMIT an
  //   import ran or any publication an export performed -- and before the
  //   outcome is read and posted back to the main thread. It is the one point
  //   where a cancellation is genuinely too late: the rows are committed or the
  //   file is on disk and nothing the worker does afterwards can undo them.
  // - Argument: the row count the transfer ended with.
  // - It must not block and must not throw. It runs inside the worker's task,
  //   so a hook that blocks holds that worker, and a hook that throws is caught
  //   at the call site: the exception becomes a warning on the transfer result
  //   and the outcome is still posted back here, so no result is ever lost with
  //   it. See `run_post_transfer_hook` in `src/ui/app_editor_session.cpp`.
  void set_post_transfer_hook(std::function<void(std::size_t)> hook);
  // Test seam: the settle budget `shutdown_background_workers()` gives each
  // worker. Production uses the documented default; a test that has to drive a
  // worker past its deadline shortens it instead of waiting for the real one.
  void set_shutdown_settle_timeout(std::chrono::milliseconds timeout);
  // The counters for what happened to the posted results. The handle is owned
  // by the mailbox, not by the app, so it stays readable after the app is gone:
  // that is how a test asserts that nothing was applied to a destroyed app.
  [[nodiscard]] std::shared_ptr<BackgroundDeliveryRecord> background_delivery_record() const;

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
    // The browser grid's window, from the same plan the renderer uses: where the
    // selection sits and which part of the table is actually drawn. This is what
    // "the selected row and column are reachable" is asserted against, instead of
    // trusting that the frame merely exists.
    int grid_first_visible_column = 0;
    int grid_visible_columns = 0;
    int grid_selected_column = 0;
    // Effective widths of the browser grid's columns, in terminal cells: the
    // natural width, or the manual one where a key set it.
    std::vector<std::size_t> grid_column_widths;
    int grid_selected_row = 0;
    int grid_first_visible_row = 0;
    int grid_visible_rows = 0;
    // Object list as the browser shows it, to check DDL refreshes it.
    std::vector<std::string> object_names;
    // What the browser page is currently bound to. The sidebar index is not an
    // identity, so tests assert on the bound object/key instead: a relist must
    // either rebind the page to the same object or clear it, never keep one
    // table's page while a different object is selected.
    std::string selected_table;
    std::string row_identity_table;
    std::vector<std::string> page_columns;
    std::size_t page_rows = 0;
    long long page_total_rows = 0;
    // Metadata cache traffic. Rendering must not add to `cache_misses`: anything
    // that does is a query hiding inside a draw.
    long long cache_misses = 0;
    long long cache_hits = 0;
    // What the info panel actually measured, so a test can tell "not checked"
    // from "ok" instead of trusting the panel's wording.
    std::string info_integrity;
    bool info_row_counts_measured = false;
    bool info_integrity_checked = false;
    std::string sort_column;
    std::string filter_applied;
    // Transaction/session truth, so a test can check what the connection actually
    // holds instead of trusting the status line.
    std::size_t pending_changes = 0;
    bool session_open = false;
    // A transaction the connection holds that the grid editor does not own, e.g.
    // a script that ran `BEGIN` and never committed.
    bool connection_transaction_open = false;
    // True while any worker runs an operation (visible busy state).
    bool background_busy = false;
    // Which worker is busy, by name; empty when none is.
    std::string busy_worker;
    bool editor_owns_transaction = false;
    // Exit state: a quit request that still needs an answer, and a quit the app
    // has actually granted.
    bool exit_pending = false;
    bool exit_requested = false;
    std::string confirm_action;
    // A history problem that stays on screen until the next history operation
    // succeeds, so a query summary cannot wipe it away.
    std::string history_notice;
    // The same notice as the overlay renders it, empty while the history overlay is
    // closed: the notice has to be visible there too, not only in the status line.
    std::string history_overlay_notice;
    // The whole status line as rendered, durable notice included, so a test can
    // check what the user would actually see at the bottom of the screen.
    std::string status_line;
  };
  [[nodiscard]] UiSnapshot snapshot() const;

 private:
  // --- data loading ------------------------------------------------------
  void refresh_objects();
  // Reads the connection's transaction state once, here rather than while
  // drawing: the status line reports it, and a frame may not reach the database
  // to ask. Every path that can change it ends in a reload.
  void sync_connection_transaction_state();
  void reload_page();
  void select_object(std::size_t index);
  void load_schema();

  // --- navigation --------------------------------------------------------
  void move_object_selection(int delta);
  void move_row_selection(int delta);
  void move_column_selection(int delta);
  // Manual per-column widths for the browser grid. They live in the session
  // only -- nothing is persisted -- and the selected column is the one adjusted.
  void adjust_selected_column_width(int delta);
  void reset_selected_column_width();
  void reset_all_column_widths();
  // Number of columns that fit the terminal right now (sideways paging step).
  [[nodiscard]] int visible_column_count(const services::PageResult& data,
                                         bool manual_widths = false) const;
  void scroll_columns(int delta);
  void change_page(int delta);
  void goto_first_or_last_page(bool last);
  void cycle_sort();
  void change_page_size(int delta);
  void apply_filter();

  // --- row-count cache ---------------------------------------------------
  // Drops the remembered counts of every table the pending edit session has
  // written to. The displayed page is read from the same connection as the
  // pending writes, so a count measured afterwards describes the same snapshot
  // the rows do; keeping the pre-write count would leave the page total (and
  // therefore the reachable pages) describing something else.
  void invalidate_pending_write_counts();
  // Drops the counts a write to one known table can affect, including a trigger
  // or a foreign key cascade that carries it into another table.
  void invalidate_counts_after_write(const std::string& table);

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
  // Ends the SQL session's transaction (a script ran `BEGIN` without `COMMIT`;
  // since T18 that session lives on the SQL worker's own connection) and says
  // what the backend actually did. It has no authority over the session: the
  // caller that owns the quit decision decides whether the app may exit, from
  // this result. Returns whether the session is now free of a transaction.
  bool settle_connection_transaction(bool commit);
  // The guarded part of leaving: refuses while unsaved work is pending. Returns
  // whether the app should exit now.
  bool settle_exit();
  // The exit guards, one owner at a time. After one owner's work is settled
  // this checks whether the *next* owner still holds pending work and asks
  // about it; only when no owner does is the exit granted. Without the chain,
  // discarding the grid's work would let the shutdown roll back the SQL
  // session's open transaction without ever asking -- one owner's answer
  // discarding another's work.
  bool grant_exit_or_next_guard();
  // Leaves the session with nothing pending and no transaction held, for the
  // terminal-loss case where no answer can be asked for.
  void abandon_session();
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
  // Applies a finished transfer on the main thread: the status, the overwrite
  // question and the grid reload all happen here, never on the worker.
  void apply_import_result(const std::string& table, services::TransferResult result,
                           bool cancelled);
  void apply_export_result(const std::filesystem::path& target,
                           services::TransferResult result, bool cancelled);

  void open_prompt(PromptMode mode, std::string label, std::string initial);
  void submit_prompt();
  void ask_confirm(std::string message, ConfirmAction action);
  // Exports one selection to `target`, asking before replacing an existing file.
  void run_export_to(const std::filesystem::path& target, int selection,
                     const services::ExportOptions& options);
  // Relists objects after a script ran, so DDL is reflected immediately. Returns
  // the notice to show when the displayed object is gone or was rebound, so the
  // caller does not overwrite it with an ordinary query summary.
  [[nodiscard]] std::string refresh_objects_after_script();
  // Index of `name`/`kind` in the current object list, or `objects_.size()` when
  // it is not listed. Used instead of remembering a sidebar index, which points
  // at a different object once the list changes.
  [[nodiscard]] std::size_t find_object(const std::string& name,
                                        models::ObjectKind kind) const;
  // Drops everything bound to the previously displayed object in one transition:
  // page, key, selection, schema, sort/filter context and definition.
  void clear_browser_selection(const std::string& reason);
  // Rebinds page, key, schema and definition to the object now at `index`,
  // dropping sort/filter context that the relisted object cannot support.
  void rebind_browser(std::size_t index);
  // What a failed mutation may honestly say about the work that was already
  // pending: the backend can roll the whole transaction back, and then the
  // earlier edits are gone and must not be described as preserved.
  [[nodiscard]] std::string mutation_failure_suffix(std::size_t previous_pending);
  // False when the identity describes a different object than the one displayed:
  // a mutation captured before a DDL relist must never be applied to another
  // table that happens to sit at the same sidebar index.
  [[nodiscard]] bool identity_matches_current(const services::RowIdentity& identity) const;
  void submit_confirm(bool accept);

  // --- status ------------------------------------------------------------
  void set_status(std::string message);
  // Copies the history's last error into the durable notice.
  void note_history_problem();
  [[nodiscard]] std::string status_text() const;
  [[nodiscard]] bool has_selection() const;

  // --- rendering ---------------------------------------------------------
  // Every drawing function below is const and reads state that was loaded before
  // the frame: none of them may reach the database (see the render tests).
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
      services::SortDirection sort_direction, bool focused, int column_offset,
      bool manual_widths = false) const;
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
  // Which columns fit, and how wide each one is, in terminal cells. The browser
  // grid honours the manual per-column widths; the query results always plan
  // from the data they hold.
  [[nodiscard]] table_layout::ColumnPlan grid_plan(const services::PageResult& data,
                                                   int selected_column, int column_offset,
                                                   bool manual_widths = false) const;
  // Natural widths with the manual overrides applied (browser grid only).
  [[nodiscard]] std::vector<std::size_t> planned_column_widths(
      const services::PageResult& data, bool manual_widths) const;
  [[nodiscard]] static std::string manual_width_key(const std::string& table,
                                                    const std::string& column);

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

  // Records database statements that happen while a frame is drawn; installed on
  // the connection in the constructor.
  RenderQueryProbe render_probe_;
  std::unique_ptr<database::Database> database_;
  std::unique_ptr<services::SchemaService> schema_service_;
  // Memoised metadata: rendering must never query, and navigating a table must
  // not re-measure it every time.
  std::unique_ptr<services::SchemaCache> schema_cache_;
  std::unique_ptr<services::TableDataService> table_data_;
  std::unique_ptr<services::DataEditor> editor_;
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
  // The inspector is a modal overlay like the prompts: it consumes every key
  // itself (scrolling and closing), so no key can reach the grid underneath it.
  bool handle_inspect_event(const ftxui::Event& event);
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

  std::unique_ptr<services::QueryHistory> history_;
  // Set once `settle_exit()` accepted the quit. `run()` acts on it by calling
  // `ftxui::App::Exit()`; the keyboard tests only read it.
  bool exit_requested_ = false;
  // A quit that is still waiting for its yes/no answer. Distinct from
  // `exit_confirmed_`, which only becomes true once the answer is in.
  bool exit_pending_request_ = false;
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
  // What the user has asked the info panel to measure. Opening it is cheap;
  // counting every table and checking integrity are separate requests.
  bool database_info_exact_counts_ = false;
  bool database_info_check_integrity_ = false;
  // The status the info panel should report once the measurement that is running
  // comes back: the request is submitted to the check worker, so the message
  // belongs to the result, not to the key press that asked for it.
  std::string database_info_pending_status_;
  std::string inspector_text_;
  // Scroll positions of the two text overlays; render is const, so they are
  // mutable the same way the schema pane's is.
  mutable int help_scroll_ = 0;
  mutable int inspector_scroll_ = 0;
  mutable int info_scroll_ = 0;
  // Manual column widths of the browser grid, keyed by table + column. Session
  // state only: a fresh App measures every column again.
  std::map<std::string, std::size_t> manual_widths_;

  models::TableSchema table_schema_;
  bool schema_loaded_ = false;
  // Cached from `sync_connection_transaction_state()`; see above.
  bool connection_transaction_open_ = false;
  // Updated while rendering so the scroll position can be clamped to the
  // content; rendering itself performs no queries.
  mutable int schema_scroll_ = 0;
  mutable int schema_line_count_ = 0;

  // Editing / prompt state.
  std::optional<services::RowIdentity> row_identity_;

  // The cell an open edit prompt belongs to. The prompt is answered with the
  // *stored* value in mind, not with whatever the display string happens to be:
  // an untouched prompt must not rewrite a BLOB placeholder or a rounded REAL.
  struct CellEditTarget {
    std::string table;
    services::RowIdentity identity;
    std::vector<database::SqlValue> keys;
    std::string column;
    // The value as stored, before any display conversion.
    database::SqlValue stored;
    // Display text the prompt was pre-filled with.
    std::string prefilled;
  };
  std::optional<CellEditTarget> pending_cell_edit_;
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
  // Set from the query history's last error. Unlike the status line it is not
  // replaced by the next message: losing a statement from history is worth
  // seeing, and the summary of the query that caused it would hide it.
  std::string history_notice_;

  // Terminal geometry, refreshed at the beginning of every frame.
  int term_width_ = 100;
  int term_height_ = 30;

  // --- background operation plumbing (T18) --------------------------------
  struct Mailbox;  // defined below; a shared_ptr member only needs the name
  // One worker per long-operation class; each owns its thread and its
  // connection. See `background_worker.hpp` and docs/architecture.md.
  std::unique_ptr<BackgroundWorker> sql_worker_;
  std::unique_ptr<BackgroundWorker> transfer_worker_;
  std::unique_ptr<BackgroundWorker> check_worker_;
  std::filesystem::path worker_database_path_;
  bool worker_read_only_ = false;

  // The mailbox: results the workers post are closures that run here, on the
  // main thread. The production loop drains it at the top of every frame
  // (posting wakes the screen); tests drain it through `press()`/`drain_background()`.
  //
  // It is not part of the app's own storage. A worker that overruns its
  // shutdown deadline outlives `App`, and it must still have somewhere safe to
  // hand its result -- so the mailbox is a shared control block that every
  // submitted task carries a copy of, and that discards what arrives once the
  // app is retired. See `Mailbox` and docs/architecture.md.
  std::shared_ptr<Mailbox> mailbox_;
  // Test gate, null in production. Armed means `press()` must not wait.
  std::function<void(const std::string&)> worker_gate_;
  // Hook handed to transfer options so tests can cancel at an exact record.
  std::function<void(std::size_t)> transfer_progress_hook_;
  // Test seam, null in production: run on the transferring thread at the
  // irreversible boundary of a transfer, under the contract documented at
  // `set_post_transfer_hook`. Copied into each transfer task at submit time.
  std::function<void(std::size_t)> post_transfer_hook_;
  // Thread that applied the last posted result; tests assert it is the main
  // thread, because workers never apply anything themselves.
  std::thread::id last_result_apply_thread_;
  std::thread::id main_thread_id_;

  // Applies everything currently posted, on this thread.
  void apply_posted_results();
  // The channel worker results travel on, and the only part of the app a worker
  // thread is allowed to reach.
  //
  // Every submitted task captures a copy of it, so the channel is alive exactly
  // as long as the last task that can still post to it -- independently of the
  // app. `retire()` is the one-way switch `~App()` turns first: after it, a
  // posted result is counted as dropped and thrown away instead of queued, and
  // whatever is already queued is discarded unread. No closure is therefore
  // ever run against an app that is being destroyed, not even one a worker
  // managed to deliver after the app had begun to disappear.
  struct Mailbox {
    // Counts, published where they outlive the app. See `BackgroundDeliveryRecord`.
    std::shared_ptr<BackgroundDeliveryRecord> record;
    std::mutex mutex;
    std::vector<std::function<void()>> tasks;
    // Installed by `run()` before the loop: pokes the screen so a posted result
    // is applied without waiting for the next key. Null in tests. Only ever
    // called from `post()`, and never once the mailbox is retired.
    std::function<void()> wake;
    bool retired = false;

    // Takes a result from any thread. After retirement the result is counted as
    // dropped and discarded; nothing here can reach the app.
    void post(std::function<void()> task);
    // One-way: stops accepting results and discards what is queued.
    void retire();
    // Installs or removes the screen wake-up (main thread, before the loop).
    void set_wake(std::function<void()> wake_function);
  };

  // Hands `task` to `mailbox` for the main thread. Static on purpose: a worker
  // task must be able to deliver without an app to deliver it, and a static
  // makes that visible at every call site.
  static void post_to_main(const std::shared_ptr<Mailbox>& mailbox,
                           std::function<void()> task);
  [[nodiscard]] std::vector<BackgroundWorker*> all_workers();
  // Cancels every busy worker, waits for all of them, applies what they posted.
  bool settle_busy_operations();
  // Retires the mailbox -- from here on nothing a worker can post reaches this
  // app -- and then shuts every worker down: cancel, settle, close the
  // connection on its own thread, join. Runs once the exit was granted and
  // before the session ends, and again from `~App()`.
  void shutdown_background_workers();
  // The settle budget for the shutdown above. Bounded on purpose: a task that
  // ignores cancellation for this long is left to finish on its own thread,
  // where it can only touch state it owns.
  std::chrono::milliseconds shutdown_settle_timeout_{std::chrono::seconds(30)};
  // The SQL session's cached transaction state, updated only by results applied
  // on the main thread (the worker's connection is never read from here).
  bool sql_session_transaction_open_ = false;
  // Result of the last settle request, filled by the apply step.
  struct SettleResult {
    bool not_open = false;
    bool still_open = false;
    std::string error;
  };
  std::optional<SettleResult> last_settle_result_;

  // SQL dispatch: submits the editor buffer to the SQL worker and applies the
  // outcome when it comes back. `cancelled` says whether the cancellation flag
  // was set when the operation ended, so a cancelled run publishes no output.
  void submit_sql_job();
  void apply_sql_outcome(services::QueryOutcome outcome, bool cancelled,
                         bool session_transaction_open);
  // Database info via the check worker: the same measurement, cancellable.
  void submit_database_info_job();
  void apply_database_info_result(services::DatabaseStatistics stats, bool loaded,
                                  std::string error, bool cancelled);
  // Applies the result of a COMMIT/ROLLBACK request to the SQL session; fills
  // `last_settle_result_` and the cached session transaction state.
  void apply_settle_result(bool commit, SettleResult result);
};

}  // namespace dbexplorer::ui
