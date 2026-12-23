// T18-R5: cancellation that provably lands *while* an operation is running.
//
// The other cancellation tests prove what a cancelled operation leaves behind;
// they do not prove that the cancellation reached a statement that was actually
// executing. A worker gate runs before the task's work and `background_busy` is
// set at submit time, so neither can show that a running SQLite statement was
// interrupted. These cases use the progress seam documented in
// `include/dbexplorer/database/progress_probe.hpp`: the SQLite progress handler
// runs on the stepping thread every 256 virtual machine instructions, which is
// an observation of work in progress and the only place a cancellation can be
// requested from inside the statement itself.
//
// Every outcome below is asserted against state that was persisted -- a
// connection this file opened separately from the application's, or the bytes on
// disk -- never against the status line alone.
//
// Synchronization is by barrier, not by delay: the test waits on the progress
// counter the running statement itself increments. The single poll is a bounded
// wait for that condition; no assertion depends on how long it took.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/progress_probe.hpp"
#include "dbexplorer/ui/app.hpp"

namespace {
using ftxui::Event;
using dbexplorer::ui::App;
using dbexplorer::ui::Overlay;

void type_text(App& app, const std::string& text) {
  for (const char c : text) app.press(Event::Character(c));
}

void run_sql(App& app, const std::string& sql) {
  type_text(app, sql);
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

// ---------------------------------------------------------------------------
// The progress barrier.
//
// `Midflight` is the state a probe on the worker thread increments. It is owned
// through a shared pointer, so a probe that is still installed on a worker thread
// after the case has moved on finds an inert state instead of freed memory, and
// `armed` is the switch that makes it inert: once a case disarms it, the probe
// returns without counting or cancelling.
// ---------------------------------------------------------------------------
class Midflight {
 public:
  // The gate hook: installed on the app and run on the worker thread before
  // each task. It clears any earlier probe on this thread and installs a fresh
  // one for the worker named `worker`, so a stale hook can never step under a
  // later task.
  std::function<void(const std::string&)> gate(std::string worker) const {
    return [state = state_, worker = std::move(worker)](const std::string& name) {
      dbexplorer::database::detail::clear_thread_progress_probe();
      if (name != worker || !state->armed.load(std::memory_order_acquire)) return;
      dbexplorer::database::detail::set_thread_progress_probe([probe_state = state] {
        if (!probe_state->armed.load(std::memory_order_acquire)) return;
        const std::size_t hit = probe_state->hits.fetch_add(1) + 1;
        const std::size_t cancel_at = probe_state->cancel_at.load(std::memory_order_acquire);
        if (cancel_at != 0 && hit >= cancel_at) {
          const auto callback = probe_state->on_threshold;  // published before `armed`
          if (callback) callback();
        }
      });
    };
  }

  // Publishes the callback and the threshold, then arms. Call before submitting
  // the work: the probe is installed by the gate of the next task.
  void arm(std::size_t cancel_at, std::function<void()> on_threshold) {
    REQUIRE(!state_->armed.load());
    state_->on_threshold = std::move(on_threshold);
    state_->cancel_at.store(cancel_at, std::memory_order_release);
    state_->armed.store(true, std::memory_order_release);
  }

  // Arms with no threshold at all: nothing is cancelled on its own, only when
  // `cancel_now` asks for it.
  void arm_later(std::function<void()> on_threshold) {
    REQUIRE(!state_->armed.load());
    state_->on_threshold = std::move(on_threshold);
    state_->cancel_at.store(0, std::memory_order_release);
    state_->armed.store(true, std::memory_order_release);
  }

  // Requests the cancellation the probe is waiting for: the running statement
  // sees it at its very next progress point, which is still inside the
  // statement. Only meaningful while armed.
  void cancel_now() { state_->cancel_at.store(1, std::memory_order_release); }

  // Disarms: a probe that fires afterwards does nothing at all.
  void disarm() { state_->armed.store(false, std::memory_order_release); }

  [[nodiscard]] std::size_t hits() const {
    return state_->hits.load(std::memory_order_relaxed);
  }

 private:
  struct State {
    std::atomic<std::size_t> hits{0};
    std::atomic<std::size_t> cancel_at{0};
    std::atomic<bool> armed{false};
    std::function<void()> on_threshold;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

// Waits until the probe has counted at least `count` progress callbacks.
bool wait_hits(const Midflight& probe, std::size_t count, int timeout_ms = 30000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (probe.hits() >= count) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return probe.hits() >= count;
}

// A table big enough that a scan or an INSERT..SELECT over it is unambiguously a
// long operation: thousands of progress callbacks before it can finish.
void seed_scan_table(dbexplorer_test::TempDatabase& fixture, const char* name, int rows) {
  fixture.execute(std::string{"CREATE TABLE "} + name + " (id INTEGER PRIMARY KEY, payload TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < " +
                  std::to_string(rows) + ") INSERT INTO " + name +
                  " (payload) SELECT 'payload-' || i FROM c");
}

std::string read_whole_file(const std::filesystem::path& path) {
  std::ifstream input{path};
  return std::string{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}
}  // namespace

TEST_CASE("A cancellation lands while the statement is stepping and persists nothing",
          "[ui][background][cancel][midflight][regression]") {
  dbexplorer_test::TempDatabase fixture{"midflight_cancel_write"};
  seed_scan_table(fixture, "scan", 150000);
  fixture.execute("CREATE TABLE log (id INTEGER PRIMARY KEY, note TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  Midflight probe;
  app.set_worker_gate(probe.gate("sql"));
  // The cancellation is requested from inside the running statement, at a known
  // progress point: 400 callbacks are 102,400 virtual machine instructions into
  // an INSERT..SELECT over 150,000 rows, so the statement is nowhere near done.
  probe.arm(400, [&app] { app.request_cancellation(); });

  app.press(Event::F2);
  type_text(app, "INSERT INTO log (note) SELECT 'row-' || id FROM scan;");
  app.press(Event::CtrlE);

  // Barrier: the statement is stepping. Without this the case could not tell an
  // interruption of a running statement from a cancellation that landed first.
  REQUIRE(wait_hits(probe, 400));
  const std::size_t at_cancel = probe.hits();
  REQUIRE(at_cancel >= 400);

  // The interruption settles on its own: the progress handler returns non-zero
  // and SQLite aborts the statement.
  REQUIRE(app.workers_idle(30000));
  probe.disarm();
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status << " hits=" << at_cancel);
  REQUIRE(after.status.find("Cancelled") == 0);
  REQUIRE_FALSE(after.background_busy);
  // Nothing was published: the results pane keeps what it had.
  REQUIRE_FALSE(after.query_executed);
  // The reported outcome matches the persisted state: SQLite rolled the whole
  // interrupted statement back, so the app must not claim rows were changed.
  REQUIRE(after.query_changes == 0);
  REQUIRE(after.status.find("row(s) changed") == std::string::npos);
  // ... and the bytes agree, read on a connection this file owns.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM log") ==
          std::vector<std::string>{"0"});
  app.press(Event::F10);
}

TEST_CASE("A cancellation inside the session's open transaction rolls the whole transaction back",
          "[ui][background][cancel][midflight][regression]") {
  dbexplorer_test::TempDatabase fixture{"midflight_cancel_transaction"};
  seed_scan_table(fixture, "scan", 150000);
  fixture.execute("CREATE TABLE w (id INTEGER PRIMARY KEY, note TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  // The session opens a transaction and puts a row in it. Those bytes are the
  // owner's pending work at the moment the next statement is interrupted.
  app.press(Event::F2);
  run_sql(app, "BEGIN; INSERT INTO w (note) VALUES ('first');");
  REQUIRE(app.snapshot().connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM w") ==
          std::vector<std::string>{"0"});  // uncommitted: invisible to another owner

  Midflight probe;
  app.set_worker_gate(probe.gate("sql"));
  probe.arm(400, [&app] { app.request_cancellation(); });
  clear_sql(app);
  type_text(app, "INSERT INTO w (note) SELECT 'row-' || id FROM scan;");
  app.press(Event::CtrlE);

  REQUIRE(wait_hits(probe, 400));
  REQUIRE(app.workers_idle(30000));
  probe.disarm();
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status);
  REQUIRE(after.status.find("Cancelled") == 0);
  // SQLite rolls an interrupted *writing* statement's whole transaction back:
  // there is no savepoint to return to. The app reports what the backend did, so
  // the session's transaction is gone and it must not offer to settle one.
  REQUIRE_FALSE(after.connection_transaction_open);
  REQUIRE(after.status.find("transaction is still open") == std::string::npos);
  REQUIRE(after.status.find("row(s) changed") == std::string::npos);
  // The interrupted statement's rows are gone, and so is the row that was pending
  // in the same transaction: the whole transaction rolled back, counted on a
  // connection this file owns.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM w") ==
          std::vector<std::string>{"0"});
  app.press(Event::F10);
}

TEST_CASE("An interrupted read leaves another owner's pending work untouched",
          "[ui][background][cancel][midflight][ownership]") {
  dbexplorer_test::TempDatabase fixture{"midflight_owner_isolation"};
  seed_scan_table(fixture, "scan", 150000);
  fixture.execute("CREATE TABLE grid (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO grid VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "grid");

  // Owner 1: a long read on the SQL worker that is still executing when the
  // cancellation is requested below. No explicit transaction, so the interruption
  // cannot leave a lock behind for the other owner.
  Midflight probe;
  app.set_worker_gate(probe.gate("sql"));
  // Nothing is cancelled on its own here: this case cancels from the main
  // thread while the statement is provably stepping, so the interruption has to
  // reach a running statement rather than beat one to the starting line.
  probe.arm_later([&app] { app.request_cancellation(); });
  app.press(Event::F2);
  type_text(app, "SELECT COUNT(*) FROM scan WHERE payload LIKE '%no-such-bytes%';");
  app.press(Event::CtrlE);
  REQUIRE(wait_hits(probe, 400));
  REQUIRE(app.snapshot().background_busy);

  // Owner 2: while that statement runs, the grid session takes unsaved work on
  // the main connection. Keys still go through, so the edit happens with the
  // operation genuinely in flight.
  app.press(Event::Escape);
  app.press(Event::ArrowRight);
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_text(app, "changed");
  app.press(Event::Return);
  REQUIRE(app.snapshot().pending_changes == 1);

  // The read is interrupted where it was: the request lands on a statement
  // that is still stepping (the counter kept moving), not on one that already
  // finished.
  const std::size_t before_cancel = probe.hits();
  probe.cancel_now();
  REQUIRE(app.workers_idle(30000));
  REQUIRE(probe.hits() > before_cancel);
  probe.disarm();
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status);
  REQUIRE(after.status.find("Cancelled") == 0);
  REQUIRE_FALSE(after.query_executed);
  // The other owner's work is untouched: still pending, still uncommitted, and
  // its bytes are the old ones on a connection this file owns.
  REQUIRE(app.snapshot().pending_changes == 1);
  REQUIRE(column_values(fixture, "SELECT v FROM grid") == std::vector<std::string>{"a"});

  // And it is still settleable by its own owner afterwards: the grid commits its
  // edit -- which only the main connection can do -- and the new value appears.
  app.press(Event::CtrlS);
  REQUIRE(column_values(fixture, "SELECT v FROM grid") == std::vector<std::string>{"changed"});
  app.press(Event::F10);
}

TEST_CASE("A transfer that already committed is reported as committed after a late cancellation",
          "[ui][background][cancel][midflight][boundary]") {
  dbexplorer_test::TempDatabase fixture{"midflight_import_boundary"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  const auto source_path =
      dbexplorer_test::unique_temp_path("midflight_import_boundary.csv");
  dbexplorer_test::FileGuard source{std::move(source_path)};
  {
    std::ofstream output{source.path()};
    output << "id,v\n";
    for (int i = 1; i <= 20; ++i) output << i << ",row" << i << "\n";
  }
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_text(app, source.path().string());
  // A gate that lets everything through turns `press` into a submit without a
  // drain, so the transfer can finish and commit while its result is still
  // unapplied when the cancellation arrives.
  app.set_worker_gate([](const std::string&) {});
  // The late cancellation is delivered on the transferring thread at the point
  // where it is genuinely too late: the post-transfer seam (documented, null in
  // production) runs after `csv_to_table` has returned, so the COMMIT has
  // already run and the rows are in the database. It calls the very same
  // `request_cancellation()` a key press calls, against the worker that is
  // still busy with this import.
  std::atomic<bool> late_cancellation{false};
  std::atomic<std::size_t> rows_at_seam{0};
  app.set_post_transfer_hook([&app, &late_cancellation, &rows_at_seam](std::size_t rows) {
    rows_at_seam.store(rows);
    app.request_cancellation();
    late_cancellation.store(true);
  });
  app.press(Event::Return);

  // Barrier: the import is finished on the worker, its rows are committed, and
  // nothing has been applied on the main thread yet.
  REQUIRE(app.workers_idle(30000));
  REQUIRE_FALSE(app.snapshot().query_executed);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"20"});
  // Past the point of no return, and the cancellation really reached it: the
  // seam ran with the committed row count and the worker's token is set. That
  // observation is what makes this a late cancellation instead of a request no
  // worker was ever asked to honour.
  REQUIRE(late_cancellation.load());
  REQUIRE(rows_at_seam.load() == 20);
  REQUIRE(app.cancellation_requested());

  app.set_post_transfer_hook(nullptr);
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status);
  // The message says what is in the database: committed rows that nothing rolled
  // back. It never claims the import was undone.
  REQUIRE(after.status.find("Import committed 20 row(s)") == 0);
  REQUIRE(after.status.find("nothing was committed") == std::string::npos);
  REQUIRE_FALSE(app.snapshot().background_busy);
  // The persisted state agrees with the message.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"20"});
  app.press(Event::F10);
}

TEST_CASE("An export that already published is reported as published after a late cancellation",
          "[ui][background][cancel][midflight][boundary]") {
  dbexplorer_test::TempDatabase fixture{"midflight_export_boundary"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  const auto target_path =
      fixture.path().parent_path() / (fixture.path().stem().string() + "_boundary.csv");
  dbexplorer_test::FileGuard target{target_path};
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_text(app, target.path().string());
  app.set_worker_gate([](const std::string&) {});
  // A cancellation delivered on the transferring thread after the export has
  // returned: the publication rename has already run, so the file is on disk and
  // cannot be un-published. The worker is still busy, so this is a request that
  // is really delivered to it.
  std::atomic<bool> late_cancellation{false};
  std::atomic<std::size_t> rows_at_seam{0};
  app.set_post_transfer_hook([&app, &late_cancellation, &rows_at_seam](std::size_t rows) {
    rows_at_seam.store(rows);
    app.request_cancellation();
    late_cancellation.store(true);
  });
  app.press(Event::Return);

  REQUIRE(app.workers_idle(30000));
  REQUIRE(late_cancellation.load());
  REQUIRE(rows_at_seam.load() == 2);
  REQUIRE(app.cancellation_requested());
  // The file is on disk before its result is applied: the rename is the
  // irreversible boundary and the bytes are already there.
  const std::string bytes = read_whole_file(target.path());
  REQUIRE_FALSE(bytes.empty());

  app.set_post_transfer_hook(nullptr);
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status);
  // The message names the published file and states the cancellation as a fact
  // about the request. It must never describe the file that exists as "nothing
  // was published".
  REQUIRE(after.status.find("nothing was published") == std::string::npos);
  REQUIRE(after.status.find("cancellation") != std::string::npos);
  REQUIRE(after.status.find("2 row(s)") != std::string::npos);
  REQUIRE_FALSE(app.snapshot().background_busy);
  // The message matches the filesystem: the published file is still there with
  // the same bytes.
  REQUIRE(read_whole_file(target.path()) == bytes);
  app.press(Event::F10);
}

TEST_CASE("A post-transfer hook that throws still reports the transfer outcome",
          "[ui][background][midflight][boundary]") {
  // The seam's contract (`App::set_post_transfer_hook`) says the hook must not
  // throw. A test seam is still a hook a test can get wrong, so this case checks
  // what the application owes anyway: a throwing hook must not cost the transfer
  // its outcome. Without the guard at the call site the exception unwinds the
  // worker's task, the worker swallows it and the result that was about to be
  // posted -- 20 committed rows -- is never reported.
  dbexplorer_test::TempDatabase fixture{"midflight_throwing_hook"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  const auto source_path = dbexplorer_test::unique_temp_path("midflight_throwing_hook.csv");
  dbexplorer_test::FileGuard source{std::move(source_path)};
  {
    std::ofstream output{source.path()};
    output << "id,v\n";
    for (int i = 1; i <= 20; ++i) output << i << ",row" << i << "\n";
  }
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_text(app, source.path().string());
  app.set_worker_gate([](const std::string&) {});
  std::atomic<int> hook_calls{0};
  app.set_post_transfer_hook([&hook_calls](std::size_t) -> void {
    hook_calls.fetch_add(1);
    throw std::runtime_error{"the post-transfer hook failed on purpose"};
  });
  app.press(Event::Return);

  // The import ran to completion on the worker and its result is still on its
  // way: the rows are committed and nothing has been applied yet.
  REQUIRE(app.workers_idle(30000));
  REQUIRE(hook_calls.load() == 1);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") ==
          std::vector<std::string>{"20"});
  REQUIRE_FALSE(app.snapshot().background_busy);

  app.set_post_transfer_hook(nullptr);
  app.set_worker_gate(nullptr);
  app.drain_background();

  const auto after = app.snapshot();
  INFO("status: " << after.status);
  // The outcome reached the UI even though the hook threw: the committed rows are
  // reported, not silently dropped with the exception.
  REQUIRE(after.status.find("Imported 20 row(s)") == 0);
  REQUIRE_FALSE(app.snapshot().background_busy);
  // The worker is still usable afterwards, so the contained exception left no
  // state behind: another background operation is accepted and settles.
  app.press(Event::F5);
  app.drain_background();
  REQUIRE_FALSE(app.snapshot().background_busy);
  app.press(Event::F10);
}
