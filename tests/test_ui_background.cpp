// T18: database operations owned by background workers.
//
// These tests pin the ownership contract: every long operation runs on a
// dedicated worker that owns its thread and its own SQLite connection; the
// session identity of a SQL script lives on that connection; results are
// applied only on the thread that drains them; cancellation interrupts a
// running statement through the connection's progress handler; and no owner's
// work is committed or discarded by another owner's answer.
//
// Synchronization is by barrier, never by timing: a gate holds a worker at a
// known point, and a progress hook stops a transfer at a known record. The one
// poll (the gate watching the cancellation flag) is a condition the worker
// thread observes, not a wait whose duration any assertion depends on.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/ui/app.hpp"
#include "dbexplorer/ui/background_worker.hpp"

namespace {
using ftxui::Event;
using dbexplorer::ui::App;
using dbexplorer::ui::Overlay;
using dbexplorer::ui::View;

// The same helpers the keyboard suite uses, local to this translation unit.
void type_sql(App& app, const std::string& text) {
  for (const char c : text) app.press(Event::Character(c));
}

void run_sql(App& app, const std::string& sql) {
  type_sql(app, sql);
  app.press(Event::CtrlE);
}

void clear_sql(App& app) {
  const std::size_t length = app.snapshot().sql_text.size();
  for (std::size_t i = 0; i < length; ++i) app.press(Event::Backspace);
  REQUIRE(app.snapshot().sql_text.empty());
}

void clear_prompt(App& app) {
  const std::size_t length = app.snapshot().prompt_text.size();
  for (std::size_t i = 0; i < length; ++i) app.press(Event::Backspace);
}

std::vector<std::string> column_values(dbexplorer_test::TempDatabase& fixture,
                                       const std::string& sql) {
  std::vector<std::string> values;
  const auto result = fixture.get().execute(sql);
  for (std::size_t i = 0; i < result.row_count(); ++i) {
    values.push_back(result.row(i)[0].to_display_string());
  }
  return values;
}

// Holds a worker at a known point -- before the task's work -- until the test
// releases it or cancellation is requested, whichever comes first. Waiting for
// cancellation is what makes "cancel a running operation" deterministic: the
// cancel request is the release signal, so the statement always runs with the
// interruption flag already set and the progress handler is what stops it.
class HoldingGate {
 public:
  explicit HoldingGate(App& app) : app_(app) {}

  std::function<void(const std::string&)> hook() {
    return [this](const std::string&) {
      std::unique_lock<std::mutex> lock(mutex_);
      reached_ = true;
      reached_cv_.notify_all();
      // The cancellation flag is an atomic the app owns; the gate does not get
      // a notification when it changes, so the wait is a bounded poll. Nothing
      // below asserts on how quickly the gate lets go -- the assertions are on
      // the settled state `wait_idle` guarantees.
      while (!released_ && !app_.cancellation_requested()) {
        cv_.wait_for(lock, std::chrono::milliseconds(1),
                     [this] { return released_; });
      }
    };
  }

  void wait_reached() {
    std::unique_lock<std::mutex> lock(mutex_);
    reached_cv_.wait(lock, [this] { return reached_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }

 private:
  App& app_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable reached_cv_;
  bool released_ = false;
  bool reached_ = false;
};

// A table big enough that a full scan is unambiguously a "long operation".
void seed_scan_table(dbexplorer_test::TempDatabase& fixture, int rows) {
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, payload TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                  std::to_string(rows) +
                  ") INSERT INTO t (payload) SELECT 'payload-' || i FROM c");
}
}  // namespace

TEST_CASE("A SQL session spans separate UI actions and commits as one transaction",
          "[ui][background][session]") {
  dbexplorer_test::TempDatabase fixture{"bg_session_span"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // Action 1: BEGIN. Action 2: an INSERT. Action 3: a SELECT that must see the
  // INSERT even though it is not committed -- proof the three actions ran on
  // one live session, not on three connections.
  app.press(Event::F2);
  run_sql(app, "BEGIN;");
  REQUIRE(app.snapshot().connection_transaction_open);

  clear_sql(app);
  run_sql(app, "INSERT INTO t VALUES (2, 'b');");
  REQUIRE(app.snapshot().connection_transaction_open);

  clear_sql(app);
  run_sql(app, "SELECT COUNT(*) FROM t;");
  REQUIRE(app.snapshot().query_executed);
  REQUIRE(app.snapshot().query_rows == 1);
  REQUIRE(app.snapshot().query_changes == 0);

  // Action 4: the session commits as a unit.
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().status.find("Committed the open SQL transaction") == 0);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"2"});
}

TEST_CASE("Rolling a multi-action SQL session back leaves the bytes untouched",
          "[ui][background][session]") {
  dbexplorer_test::TempDatabase fixture{"bg_session_rollback"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F2);
  run_sql(app, "BEGIN; INSERT INTO t VALUES (2, 'b');");
  clear_sql(app);
  run_sql(app, "INSERT INTO t VALUES (3, 'c');");
  REQUIRE(app.snapshot().connection_transaction_open);

  app.press(Event::CtrlZ);
  REQUIRE(app.snapshot().confirm_action == "RollbackOpenTransaction");
  app.press(ftxui::Event::Character("y"));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  // Neither INSERT reached the bytes: the rollback undid the whole session.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"1"});
}

TEST_CASE("A pending grid edit refuses a competing import", "[ui][background][import]") {
  dbexplorer_test::TempDatabase fixture{"bg_import_refused"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  const auto source = dbexplorer_test::unique_temp_path("bg_import_refused.csv");
  {
    std::ofstream output{source};
    output << "id,v\n2,z\n";
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // The grid session holds unsaved work. The app starts on the data pane, so
  // the column selection moves right onto the value column and F4 edits it.
  app.press(Event::ArrowRight);
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, "changed");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);
  REQUIRE(app.snapshot().pending_changes == 1);

  // The import is refused while that work is pending, and the refusal is
  // visible: nothing was imported.
  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, source.string());
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Importing a CSV file is blocked") == 0);
  REQUIRE(app.snapshot().status.find("grid edit transaction is open") != std::string::npos);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"1"});
  std::filesystem::remove(source);
}

TEST_CASE("Cancelling a running SQL statement interrupts it and publishes nothing",
          "[ui][background][cancel]") {
  dbexplorer_test::TempDatabase fixture{"bg_cancel_sql"};
  seed_scan_table(fixture, 20000);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(Event::F2);
  type_sql(app, "SELECT COUNT(*) FROM t WHERE payload LIKE '%never-matches%';");
  app.press(Event::CtrlE);  // submitted; the worker is held at the gate

  const auto busy = app.snapshot();
  REQUIRE(busy.background_busy);
  REQUIRE(busy.busy_worker == "sql");
  REQUIRE_FALSE(busy.query_executed);
  gate.wait_reached();

  // Ctrl+C interrupts the operation through the connection's progress handler
  // and publishes nothing: the results pane keeps what it had.
  app.press(Event::CtrlC);
  app.set_worker_gate(nullptr);
  const auto after = app.snapshot();
  REQUIRE_FALSE(after.query_executed);
  REQUIRE(after.query_rows == 0);
  REQUIRE(after.status.find("Cancelled") == 0);
  REQUIRE_FALSE(after.background_busy);

  // The interruption did not touch the session or the bytes.
  REQUIRE_FALSE(after.connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"20000"});
  app.press(Event::F10);
}

TEST_CASE("A cancelled import commits nothing and publishes nothing",
          "[ui][background][cancel][import]") {
  dbexplorer_test::TempDatabase fixture{"bg_cancel_import"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  const auto source = dbexplorer_test::unique_temp_path("bg_cancel_import.csv");
  {
    std::ofstream output{source};
    output << "id,v\n";
    for (int i = 2; i < 5002; ++i) output << i << ",row" << i << "\n";
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, source.string());

  // The progress hook stops the import at a known record -- not at a timing
  // guess -- so the outcome does not depend on how fast the machine is.
  app.set_transfer_progress_hook([&app](std::size_t rows_attempted) {
    if (rows_attempted >= 500) app.request_cancellation();
  });
  app.press(Event::Return);
  app.set_transfer_progress_hook(nullptr);

  const auto after = app.snapshot();
  REQUIRE(after.status.find("Import cancelled: nothing was committed") == 0);
  REQUIRE_FALSE(after.background_busy);
  // The whole file rolled back: not even the rows before the cancellation.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"1"});
  REQUIRE(after.page_total_rows == 1);
  std::filesystem::remove(source);
  app.press(Event::F10);
}

TEST_CASE("An import cancelled on its final record commits nothing",
          "[ui][background][cancel][import][regression]") {
  // The progress callback of the last record is the point where the old import
  // loop could no longer see the cancellation: the per-record check runs before
  // a record is read, so the flag was set, end of file was reached, and the
  // transaction was committed while the status said nothing had been.
  for (const int records : {1, 2}) {
    dbexplorer_test::TempDatabase fixture{"bg_import_last_row"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
    const auto source = dbexplorer_test::unique_temp_path("bg_import_last_row.csv");
    {
      std::ofstream output{source};
      output << "id,v\n";
      for (int i = 1; i <= records; ++i) output << i << ",row" << i << "\n";
    }
    App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

    app.press(ftxui::Event::Character("p"));
    REQUIRE(app.snapshot().overlay == Overlay::Prompt);
    clear_prompt(app);
    type_sql(app, source.string());
    // Cancelling from the progress hook of the final record: after this call the
    // file has nothing left to read.
    app.set_transfer_progress_hook([&app](std::size_t) { app.request_cancellation(); });
    app.press(Event::Return);
    app.set_transfer_progress_hook(nullptr);

    const auto after = app.snapshot();
    INFO("records=" << records);
    REQUIRE(after.status.find("Import cancelled: nothing was committed") == 0);
    REQUIRE_FALSE(after.background_busy);
    // Counted on the fixture's own connection, not the worker's.
    REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
            std::vector<std::string>{"0"});
    REQUIRE(after.page_total_rows == 0);
    std::filesystem::remove(source);
    app.press(Event::F10);
  }
}

TEST_CASE("An import that committed is never reported as cancelled",
          "[ui][background][cancel][import][regression]") {
  // The other half of the contract: when the rows really are in the database,
  // the message says so. The status is derived from the transfer result, so a
  // committed import cannot be described as "nothing was committed" -- a claim
  // that invites a retry which duplicates the stored rows.
  dbexplorer_test::TempDatabase fixture{"bg_import_commit_message"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  const auto source = dbexplorer_test::unique_temp_path("bg_import_commit_message.csv");
  {
    std::ofstream output{source};
    output << "id,v\n1,a\n2,b\n";
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, source.string());
  std::size_t seen = 0;
  app.set_transfer_progress_hook([&seen](std::size_t rows_attempted) { seen = rows_attempted; });
  app.press(Event::Return);
  app.set_transfer_progress_hook(nullptr);

  const auto after = app.snapshot();
  REQUIRE(seen == 2);
  REQUIRE(after.status.find("Imported 2 row(s)") == 0);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"2"});
  std::filesystem::remove(source);
  app.press(Event::F10);
}

TEST_CASE("Discarding the grid's work leaves the SQL session's transaction alone",
          "[ui][background][ownership]") {
  dbexplorer_test::TempDatabase fixture{"bg_owner_isolation"};
  fixture.execute("CREATE TABLE a (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO a VALUES (1, 'a')");
  fixture.execute("CREATE TABLE b (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO b VALUES (1, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // Owner 1: the SQL session holds a read transaction on its own connection.
  app.press(Event::F2);
  run_sql(app, "BEGIN; SELECT * FROM a;");
  REQUIRE(app.snapshot().connection_transaction_open);
  app.press(Event::Escape);
  REQUIRE(app.snapshot().view == View::Browser);

  // Owner 2: the grid session holds unsaved work on the main connection. The
  // object list is one F6 away; moving onto `b` and back to the data pane is
  // how a user reaches its cells.
  app.press(Event::F6);
  app.press(Event::ArrowDown);  // table b
  REQUIRE(app.snapshot().selected_table == "b");
  app.press(Event::Return);  // the object list hands the keyboard to the data pane
  app.press(Event::ArrowRight);
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, "changed");
  app.press(Event::Return);
  REQUIRE(app.snapshot().pending_changes == 1);

  // Quit asks about the grid first. Discarding it must not exit while the SQL
  // session still holds its transaction -- the grid's answer may not settle
  // another owner's work.
  app.press(Event::F10);
  REQUIRE(app.snapshot().confirm_action == "QuitWithPendingChanges");
  app.press(ftxui::Event::Character("n"));
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE(app.snapshot().connection_transaction_open);  // the SQL session survived

  // The next guard is asked right away, without another quit key: the SQL
  // session's transaction is the user's to settle, not the grid's answer to
  // discard. The grid's work is gone either way.
  REQUIRE(app.snapshot().confirm_action == "QuitWithOpenTransaction");
  REQUIRE(column_values(fixture, "SELECT v FROM b") == std::vector<std::string>{"b"});
  app.press(ftxui::Event::Character("n"));  // roll the SQL session back and quit
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
}

TEST_CASE("Cancelling a running integrity check interrupts it and publishes nothing",
          "[ui][background][cancel][check]") {
  dbexplorer_test::TempDatabase fixture{"bg_cancel_check"};
  seed_scan_table(fixture, 20000);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // The info panel loads first (ungated), so the view is open when the check is
  // requested; then a gate holds the check worker before its task runs.
  app.press(Event::F9);
  REQUIRE(app.snapshot().view == View::DatabaseInfo);
  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(ftxui::Event::Character("i"));  // integrity check requested
  gate.wait_reached();
  const auto busy = app.snapshot();
  REQUIRE(busy.background_busy);
  REQUIRE(busy.busy_worker == "check");

  // Ctrl+C interrupts the check through its connection's progress handler. The
  // cancelled measurement publishes nothing: no integrity result, no view change.
  app.press(Event::CtrlC);
  app.set_worker_gate(nullptr);
  const auto after = app.snapshot();
  REQUIRE(after.status.find("Cancelled: the database measurement was interrupted") == 0);
  REQUIRE_FALSE(after.background_busy);
  REQUIRE_FALSE(after.info_integrity_checked);
  // The panel keeps what it said before: the cancelled check published nothing,
  // so the integrity line still reads "not checked" instead of "ok" or an error.
  REQUIRE(after.info_integrity == "not checked");
  app.press(Event::Escape);
  app.press(Event::F10);
}

TEST_CASE("Results are applied on the draining thread, never on the worker",
          "[ui][background][mailbox]") {
  dbexplorer_test::TempDatabase fixture{"bg_apply_thread"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(Event::F2);
  run_sql(app, "SELECT v FROM t;");  // held at the gate; press did not drain
  gate.wait_reached();
  gate.release();

  // The worker finishes and posts its result, but nothing is applied until
  // this thread drains: the worker never touches UI state.
  REQUIRE(app.workers_idle(30000));
  REQUIRE_FALSE(app.snapshot().query_executed);
  REQUIRE(app.snapshot().background_busy == false);

  app.drain_background();
  REQUIRE(app.snapshot().query_executed);
  REQUIRE(app.last_result_apply_thread() == std::this_thread::get_id());
  app.set_worker_gate(nullptr);
  app.press(Event::F10);
}

TEST_CASE("A guarded quit applies a finished result before asking about its transaction",
          "[ui][background][quit]") {
  dbexplorer_test::TempDatabase fixture{"bg_quit_pending_result"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(Event::F2);
  run_sql(app, "BEGIN; INSERT INTO t (v) VALUES ('b');");  // held at the gate
  gate.wait_reached();
  gate.release();

  // The worker finished and posted its result, but nothing has been applied:
  // the session still shows no open transaction.
  REQUIRE(app.workers_idle(30000));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);

  // The quit must apply the finished result first, so the transaction it left
  // open is asked about instead of being rolled back by a silent exit. Without
  // the drain in request_exit() the app grants an immediate exit here.
  app.press(Event::F10);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE(app.snapshot().connection_transaction_open);

  // Dismiss the question and disarm the gate; the session is left alive.
  app.press(Event::Escape);
  app.set_worker_gate(nullptr);
}

TEST_CASE("Quitting while an operation runs cancels it and exits cleanly",
          "[ui][background][shutdown]") {
  dbexplorer_test::TempDatabase fixture{"bg_quit_busy"};
  seed_scan_table(fixture, 20000);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(Event::F2);
  type_sql(app, "SELECT COUNT(*) FROM t WHERE payload LIKE '%never-matches%';");
  app.press(Event::CtrlE);  // held at the gate
  gate.wait_reached();

  // The quit cancels the running operation, waits for it to settle, and only
  // then grants the exit: no connection outlives the app, no result is
  // published over a cancelled operation.
  app.press(Event::F10);
  app.set_worker_gate(nullptr);
  const auto after = app.snapshot();
  REQUIRE(after.exit_requested);
  REQUIRE_FALSE(after.query_executed);
  REQUIRE_FALSE(after.background_busy);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"20000"});
}

// ---------------------------------------------------------------------------
// Shutdown lifetime safety: the settle window is bounded, so a task that
// ignores cancellation is detached and outlives the call that shut it down --
// and can outlive the app that owns it. These two cases pin what the detached
// path is allowed to do: finish its own work, close its own connection on its
// own thread, and never reach the app. Both drives are barriers, never sleeps:
// a gate holds the worker, and the waits are on the worker's own completion and
// on the delivery record's own counter.
// ---------------------------------------------------------------------------
namespace {
// A hold point that knows nothing about the app: the app is destroyed while the
// worker is still inside this gate, so a gate that polled the app would be a
// use-after-free of its own. Release is the only way out.
class DetachedGate {
 public:
  std::function<void(const std::string&)> hook() {
    return [this](const std::string&) {
      std::unique_lock<std::mutex> lock(mutex_);
      held_ = true;
      reached_cv_.notify_all();
      released_cv_.wait(lock, [this] { return released_; });
    };
  }

  void wait_held() {
    std::unique_lock<std::mutex> lock(mutex_);
    reached_cv_.wait(lock, [this] { return held_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    released_cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable reached_cv_;
  std::condition_variable released_cv_;
  bool held_ = false;
  bool released_ = false;
};
}  // namespace

TEST_CASE("A worker held past its shutdown deadline finishes on its own thread",
          "[ui][background][shutdown][regression]") {
  dbexplorer_test::TempDatabase fixture{"bg_detached_worker"};
  dbexplorer::ui::BackgroundWorker worker{"quarantine", fixture.path(), false};

  DetachedGate gate;
  worker.set_gate(gate.hook());

  std::atomic<int> tasks_run{0};
  std::atomic<bool> connection_usable{false};
  REQUIRE(worker.submit([&](dbexplorer::database::SqliteDatabase* db) {
    // The task sees the worker's own connection, never the owner's.
    connection_usable.store(db != nullptr);
    tasks_run.fetch_add(1);
  }));
  gate.wait_held();
  REQUIRE(worker.busy());

  // The deadline is injected, not waited for. Shutdown cancels and gives the
  // task the window; the held task does not use it, so shutdown returns without
  // the thread and without the task ever having run. That is the bounded wait:
  // the caller is not blocked on a task that ignores cancellation.
  worker.shutdown(std::chrono::milliseconds(20));
  REQUIRE(worker.shut_down());
  REQUIRE(tasks_run.load() == 0);

  // The detached worker is not destroyed and not abandoned half-done: released
  // now, it runs the task, closes its connection on its own thread and exits.
  // `wait_stopped` waits for exactly that, on the worker's own notification.
  gate.release();
  REQUIRE(worker.wait_stopped(std::chrono::seconds(30)));
  REQUIRE(tasks_run.load() == 1);
  REQUIRE(connection_usable.load());
}

TEST_CASE("A worker that overruns the shutdown deadline cannot reach the destroyed app",
          "[ui][background][shutdown][regression]") {
  dbexplorer_test::TempDatabase fixture{"bg_destroyed_app"};
  seed_scan_table(fixture, 20000);

  // The record belongs to the mailbox, not to the app, so it is still readable
  // after the app is gone -- which is the whole point of the invariant.
  std::shared_ptr<dbexplorer::ui::BackgroundDeliveryRecord> record;
  // The gate outlives the app on purpose: the worker still holds a copy of its
  // hook after `~App()` returns, and that copy must stay callable.
  DetachedGate gate;
  {
    App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
    record = app.background_delivery_record();

    app.set_worker_gate(gate.hook());
    app.press(Event::F2);
    type_sql(app, "SELECT COUNT(*) FROM t;");
    app.press(Event::CtrlE);  // the SQL worker is held at the gate
    gate.wait_held();
    REQUIRE(app.snapshot().background_busy);

    // A deadline far shorter than anything real: it expires with the task still
    // held, which is the pathological case the audit was about.
    app.set_shutdown_settle_timeout(std::chrono::milliseconds(20));
    // Falling out of scope here destroys the app with a worker still inside a
    // task. The mailbox is retired first, the worker is detached when the
    // deadline expires, and `~App()` returns without waiting for it.
  }

  // Only now does the task run. It reads its own connection, its captured
  // cancellation token and its applier; it delivers into a mailbox whose app is
  // gone, and the mailbox drops the result instead of running it.
  gate.release();
  REQUIRE(record->wait_for_dropped(1, std::chrono::seconds(30)));
  REQUIRE(record->applied() == 0);
  REQUIRE(record->posted() == 0);
  REQUIRE(record->dropped() == 1);
  // Nothing else was ever delivered to this app, and nothing it owns was
  // touched after its destruction began: under ASan/UBSan a closure applied to
  // the freed app -- or a task reading an app member -- is a hard failure here.
}

TEST_CASE("The UI stays responsive while a worker runs", "[ui][background][responsive]") {
  dbexplorer_test::TempDatabase fixture{"bg_responsive"};
  seed_scan_table(fixture, 20000);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  HoldingGate gate(app);
  app.set_worker_gate(gate.hook());
  app.press(Event::F2);
  type_sql(app, "SELECT COUNT(*) FROM t;");
  app.press(Event::CtrlE);  // the worker is held at the gate
  gate.wait_reached();
  REQUIRE(app.snapshot().background_busy);

  // Keys still work while the operation runs: the help overlay opens, scrolls
  // and closes, and the busy state stays visible the whole time.
  app.press(Event::F1);
  REQUIRE(app.snapshot().help_open);
  REQUIRE(app.snapshot().background_busy);
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().help_scroll > 0);
  app.press(Event::F1);
  REQUIRE_FALSE(app.snapshot().help_open);
  REQUIRE(app.snapshot().background_busy);

  app.press(Event::F10);  // quit cancels the held operation and exits
  app.set_worker_gate(nullptr);
  REQUIRE(app.snapshot().exit_requested);
}

// ---------------------------------------------------------------------------
// T18-R1 export side: a cancelled export must not publish a file, and one that
// published anyway must be reported as published. The UI used to print
// "Export cancelled: nothing was published" from the worker's cancellation flag
// alone, while the page export had written its target: the audit reproduced a
// 14-byte file next to that message. Every case below is asserted on the
// filesystem, never on the wording alone.
// ---------------------------------------------------------------------------
namespace {
// True when a temporary output file for `target` is still lying around.
bool export_temporary_left(const std::filesystem::path& target) {
  const auto prefix = target.filename().string() + ".dbexplorer-tmp-";
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator{target.parent_path(), code}) {
    if (code) return false;
    if (entry.path().filename().string().rfind(prefix, 0) == 0) return true;
  }
  return false;
}

std::string read_whole_file(const std::filesystem::path& path) {
  std::ifstream input{path};
  return std::string{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

// Opens the export menu, picks `selection` (0 visible page as CSV, 1 visible page
// as JSON, 2 the whole table as CSV) and types `target` as the destination. The
// caller decides whether to submit with Return.
void prepare_export(App& app, int selection, const std::filesystem::path& target) {
  app.press(ftxui::Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  for (int step = 0; step < selection; ++step) app.press(ftxui::Event::ArrowDown);
  app.press(ftxui::Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  for (const char c : target.string()) app.press(ftxui::Event::Character(c));
}

void seed_file(const std::filesystem::path& path, const std::string& content) {
  std::ofstream output{path};
  output << content;
}
}  // namespace

TEST_CASE("A cancelled export publishes nothing on every export path",
          "[ui][background][cancel][export][regression]") {
  // Cancellation is requested at the transfer worker's own gate, before the task
  // runs: the strongest form of "stopped", and the case the audit reproduced.
  for (const int selection : {0, 1, 2}) {
    dbexplorer_test::TempDatabase fixture{"bg_cancel_export"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
    fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 50)"
                    " INSERT INTO t (v) SELECT 'row-' || i FROM c");
    // Guarded even though a cancelled export publishes nothing: if it ever did,
    // the destination would not outlive the case in the temporary directory.
    const dbexplorer_test::FileGuard target{
        fixture.path().parent_path() /
        (fixture.path().stem().string() +
         (selection == 1 ? "_cancel.json" : "_cancel.csv"))};
    App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
    INFO("selection=" << selection);

    prepare_export(app, selection, target);
    app.set_worker_gate([&app](const std::string& worker) {
      if (worker == "transfer") app.request_cancellation();
    });
    app.press(ftxui::Event::Return);
    app.drain_background();
    app.set_worker_gate(nullptr);

    const auto after = app.snapshot();
    REQUIRE(after.status.find("Export cancelled: nothing was published") == 0);
    REQUIRE_FALSE(after.background_busy);
    // Nothing was published: no file, and no half-written temporary either.
    REQUIRE_FALSE(std::filesystem::exists(target));
    REQUIRE_FALSE(export_temporary_left(target));
    app.press(ftxui::Event::F10);
  }
}

TEST_CASE("A cancelled export over an existing file leaves its bytes alone",
          "[ui][background][cancel][export][regression]") {
  // The overwrite is confirmed first, so the export is authorized to replace the
  // file; a cancellation must still leave the previous content in place.
  for (const int selection : {0, 2}) {
    dbexplorer_test::TempDatabase fixture{"bg_cancel_export_existing"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
    fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
    // The seeded destination is removed by the guard when the case ends, so the
    // export cases leave nothing behind in the temporary directory.
    const dbexplorer_test::FileGuard target{
        fixture.path().parent_path() /
        (fixture.path().stem().string() +
         (selection == 1 ? "_existing.json" : "_existing.csv"))};
    seed_file(target, "previous content\n");
    App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
    INFO("selection=" << selection);

    prepare_export(app, selection, target);
    // An existing destination is a question the transfer itself raises, so the
    // first run reaches the confirmation before anything is cancelled.
    app.press(ftxui::Event::Return);
    app.drain_background();
    REQUIRE(app.snapshot().overlay == Overlay::Confirm);
    // The answer authorizes the overwrite; the re-run then meets a token that is
    // already set at the worker's gate.
    app.set_worker_gate([&app](const std::string& worker) {
      if (worker == "transfer") app.request_cancellation();
    });
    app.press(ftxui::Event::Character("y"));
    app.drain_background();
    app.set_worker_gate(nullptr);

    const auto after = app.snapshot();
    REQUIRE(after.status.find("Export cancelled: nothing was published") == 0);
    REQUIRE(read_whole_file(target) == "previous content\n");
    REQUIRE_FALSE(export_temporary_left(target));
    app.press(ftxui::Event::F10);
  }
}

TEST_CASE("An export cancelled on its final row publishes nothing",
          "[ui][background][cancel][export][regression]") {
  // The progress hook of the last row is the point where the export loop can no
  // longer see the cancellation: only the check at the last reversible point,
  // immediately before publication, can still stop it.
  for (const int selection : {0, 2}) {
    dbexplorer_test::TempDatabase fixture{"bg_cancel_export_last_row"};
    fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
    fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    const dbexplorer_test::FileGuard target{
        fixture.path().parent_path() /
        (fixture.path().stem().string() + "_last_row.csv")};
    seed_file(target, "previous content\n");
    App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
    INFO("selection=" << selection);

    prepare_export(app, selection, target);
    std::size_t seen = 0;
    // The overwrite is confirmed while the hook is installed; it only reacts to
    // the transfer's own progress, so the confirmation cannot disturb it.
    app.set_transfer_progress_hook([&app, &seen](std::size_t rows_written) {
      seen = rows_written;
      if (rows_written >= 3) app.request_cancellation();
    });
    app.press(ftxui::Event::Return);
    if (app.snapshot().overlay == Overlay::Confirm) app.press(ftxui::Event::Character("y"));
    app.drain_background();
    app.set_transfer_progress_hook(nullptr);

    const auto after = app.snapshot();
    REQUIRE(seen == 3);
    REQUIRE(after.status.find("Export cancelled: nothing was published") == 0);
    REQUIRE_FALSE(after.background_busy);
    REQUIRE(read_whole_file(target) == "previous content\n");
    REQUIRE_FALSE(export_temporary_left(target));
    app.press(ftxui::Event::F10);
  }
}

TEST_CASE("An export that finished is reported as exported, not cancelled",
          "[ui][background][cancel][export][control]") {
  // The control: the same gate and progress hook are installed and request
  // nothing, so the export publishes and the status says so.
  dbexplorer_test::TempDatabase fixture{"bg_export_control"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  const dbexplorer_test::FileGuard target{
      fixture.path().parent_path() / (fixture.path().stem().string() + "_control.csv")};
  App app{fixture.path(), false,
           dbexplorer_test::isolated_history_path(fixture.path())};

  prepare_export(app, 0, target);
  std::size_t seen = 0;
  app.set_transfer_progress_hook([&seen](std::size_t rows_written) { seen = rows_written; });
  app.press(ftxui::Event::Return);
  app.drain_background();
  app.set_transfer_progress_hook(nullptr);

  const auto after = app.snapshot();
  REQUIRE(seen == 2);
  REQUIRE(after.status.find("Exported 2 row(s)") == 0);
  REQUIRE(read_whole_file(target).find("id,v\n") == 0);
  REQUIRE_FALSE(export_temporary_left(target));
  app.press(ftxui::Event::F10);
}
