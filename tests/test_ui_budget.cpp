// T18 milestone 4: the measured interactive budgets.
//
// Thresholds recorded BEFORE measurement (specs/wip/blocker-fix-tasks.md,
// "Phase 17 -> T18"); they are the original numbers and are not retrofitted:
//   * p95 of UI input -> frame update latency over a scripted navigation burst,
//     measured at the event loop: at most 100 ms.
//   * TUI process RSS during a burst with retained results: at most 250 MiB.
//     Test-process RSS does not count, so that measurement is not here: the pty
//     budget scenario runs the real executable on a terminal and reads the
//     child's peak RSS through rusage (see CMakeLists `pty_budget_rss_*`).
//   * Cancellation of a long operation acknowledged within 2 s of the key.
//     "Genuinely running" here is a progress observation, not a submit-time
//     flag: the SQLite progress handler installed on the worker thread counts
//     the steps of the running statement, and the key is measured only after it
//     has counted (see the [budget][cancel] case).
//
// Fixture (the generator, kept verbatim so the run is reproducible): a
// 1,000,000-row table
//     big (id INTEGER PRIMARY KEY, payload TEXT)
// with ~200-byte payloads, filled by
//     INSERT INTO big(id, payload)
//     WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s
//                             WHERE n < 1000000)
//     SELECT n, hex(randomblob(100)) FROM s;
// and a 100x30 terminal, the geometry every budget was recorded at.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/database/progress_probe.hpp"
#include "dbexplorer/ui/app.hpp"

namespace {
using ftxui::Event;
using dbexplorer::ui::App;

// The geometry the budgets were recorded at.
constexpr int kBudgetWidth = 100;
constexpr int kBudgetHeight = 30;

// The 1M-row fixture is ~200 MiB, so it is owned and removed: leaking it left a
// database, its sidecars and its history lock behind on every run that reached
// this point, and two fixtures per CTest run (`ui_tests` and `ui_budget_tests`
// each start a process) filled the temporary directory.
//
// The fixture itself is still generated once per process and shared by both
// budget cases: generation dominates the runtime and both measurements must
// describe the same table.
//
// Two layers of cleanup, because a 200 MiB file must not survive a run. The
// owning `unique_ptr` (destroyed with the process-static holder below) is the
// layer that removes the fixture after a failing test; the `atexit` handler
// performs the same removal for an exit that runs the registered handlers
// without reaching that destructor. Neither runs when the process is killed or
// leaves through `_exit`/`abort`; that gap is accepted instead of papered over
// with a sweep of the temporary directory, which would delete files this test
// does not own. Both layers call
// `dbexplorer_test::remove_temp_database_files`, so the database, its `-wal`,
// `-shm` and `-journal` sidecars and the isolated history file all go.
std::filesystem::path& atexit_cleanup_path() {
  // Held by value and by process scope so the capture-less `atexit` handler can
  // never observe a dangling pointer; empty means "nothing left to clean".
  static std::filesystem::path path;
  return path;
}

void remove_budget_fixture_files() {
  const auto& path = atexit_cleanup_path();
  if (path.empty()) return;
  dbexplorer_test::remove_temp_database_files(path);
  atexit_cleanup_path().clear();
}

class MillionRowFixture {
 public:
  MillionRowFixture() {
    database_ = std::make_unique<dbexplorer_test::TempDatabase>("budget_1m");
    // Registered before the fill starts: an interruption during the million-row
    // insert would otherwise leave a partially written 200 MiB file behind.
    atexit_cleanup_path() = database_->path();
    std::atexit(&remove_budget_fixture_files);
    database_->execute("CREATE TABLE big (id INTEGER PRIMARY KEY, payload TEXT)");
    database_->execute(
        "INSERT INTO big(id, payload) WITH RECURSIVE s(n) AS "
        "(SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 1000000) "
        "SELECT n, hex(randomblob(100)) FROM s");
    const auto counted = database_->get().execute("SELECT COUNT(*) FROM big");
    REQUIRE(counted.row_count() == 1);
    REQUIRE(counted.rows()[0][0].to_display_string() == "1000000");
  }

  MillionRowFixture(const MillionRowFixture&) = delete;
  MillionRowFixture& operator=(const MillionRowFixture&) = delete;

  ~MillionRowFixture() {
    atexit_cleanup_path().clear();
    database_.reset();
  }

  [[nodiscard]] dbexplorer_test::TempDatabase& get() noexcept { return *database_; }

 private:
  std::unique_ptr<dbexplorer_test::TempDatabase> database_;
};

// The holder outlives every test case (so no test can observe a half-torn-down
// database) and is destroyed at process exit, before the `atexit` handler runs:
// the handler was registered first and `atexit` handlers run in reverse order,
// so by then the cleanup path is already cleared and the handler is a no-op.
dbexplorer_test::TempDatabase& million_row_fixture() {
  static std::unique_ptr<MillionRowFixture> fixture =
      std::make_unique<MillionRowFixture>();
  return fixture->get();
}

App make_app(dbexplorer_test::TempDatabase& fixture) {
  return App{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
}

double elapsed_ms(const std::chrono::steady_clock::time_point& start,
                  const std::chrono::steady_clock::time_point& stop) {
  return std::chrono::duration<double, std::milli>(stop - start).count();
}

// The 95th percentile of `samples`, sorted: the value below which 95% of the
// measurements fall. With n samples that is index ceil(0.95 * n) - 1.
double percentile_95(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  if (samples.empty()) return 0.0;
  const std::size_t index =
      (samples.size() * 95 + 99) / 100 - 1;  // ceil(0.95 * n) - 1
  return samples[index];
}
}  // namespace

TEST_CASE("A scripted navigation burst stays inside the input-to-frame budget",
          "[ui][budget][latency]") {
  auto& fixture = million_row_fixture();
  App app = make_app(fixture);
  app.set_terminal_size(kBudgetWidth, kBudgetHeight);
  REQUIRE(app.snapshot().selected_table == "big");

  // Every sample is one full event-loop cycle: the key goes through the same
  // dispatch the screen loop uses (`App::press`), the frame is composed the
  // same way the renderer composes it (`render_frame_text`), and the interval
  // between the two is the input -> frame update latency.
  std::vector<double> samples;
  const auto measure = [&](const Event& event) {
    const auto start = std::chrono::steady_clock::now();
    app.press(event);
    const auto frame = app.render_frame_text(kBudgetWidth, kBudgetHeight);
    const auto stop = std::chrono::steady_clock::now();
    REQUIRE_FALSE(frame.empty());
    samples.push_back(elapsed_ms(start, stop));
  };

  // The scripted burst: the navigation a user performs right after opening the
  // million-row table -- row moves, page moves, horizontal column scrolls, and
  // the manual-width keys. It stays on the first pages on purpose: the budget
  // measures event-loop responsiveness, and a jump to the last page is a
  // database scan, not a frame update.
  for (int i = 0; i < 20; ++i) measure(Event::ArrowDown);
  for (int i = 0; i < 10; ++i) measure(Event::PageDown);
  for (int i = 0; i < 5; ++i) measure(Event::ArrowRight);
  for (int i = 0; i < 5; ++i) measure(Event::ArrowLeft);
  for (int i = 0; i < 3; ++i) measure(Event::Character('='));
  for (int i = 0; i < 2; ++i) measure(Event::Character('-'));
  measure(Event::Character('0'));
  measure(Event::Character('*'));
  measure(Event::Home);

  REQUIRE(samples.size() == 48);
  const double p95 = percentile_95(samples);
  const double max = *std::max_element(samples.begin(), samples.end());
  std::cout << "[budget] latency p95=" << p95 << " ms max=" << max << " ms over "
            << samples.size() << " keys\n";
  REQUIRE(p95 <= 100.0);
  app.press(Event::F10);
}

TEST_CASE("Cancelling a long operation is acknowledged within two seconds",
          "[ui][budget][cancel]") {
  auto& fixture = million_row_fixture();
  App app = make_app(fixture);
  app.set_terminal_size(kBudgetWidth, kBudgetHeight);
  app.press(Event::F2);

  // Three full scans of the million-row table in one statement: long enough
  // that the cancel key lands while the statement is genuinely running. The
  // progress handler polls every 256 VM steps, so the interruption itself is
  // quick -- the two seconds are the acknowledgement, not the scan.
  const std::string scan =
      "SELECT COUNT(*) FROM big WHERE payload LIKE '%no-such-bytes%'";
  const std::string sql = scan + " UNION ALL " + scan + " UNION ALL " + scan + ";";
  for (const char c : sql) app.press(Event::Character(c));

  // The counter is owned through a shared pointer: the probe stays installed on
  // the worker thread after this case ends, and a stack local there would be a
  // dangling reference the next statement on that thread could touch.
  const auto progress_hits = std::make_shared<std::atomic<std::size_t>>(0);
  app.set_worker_gate([progress_hits](const std::string& worker) {
    dbexplorer::database::detail::clear_thread_progress_probe();
    if (worker != "sql") return;
    dbexplorer::database::detail::set_thread_progress_probe([progress_hits] {
      progress_hits->fetch_add(1);
    });
  });
  app.press(Event::CtrlE);

  // Barrier: wait until the running statement has been stepped at least 64
  // progress points (16,384 virtual machine instructions). The poll observes
  // that condition; no assertion below depends on how long it took.
  const auto submit = std::chrono::steady_clock::now();
  while (progress_hits->load() < 64 &&
         std::chrono::steady_clock::now() - submit < std::chrono::seconds(30)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto running = app.snapshot();
  INFO("status: " << running.status << " progress hits: " << progress_hits->load());
  REQUIRE(progress_hits->load() >= 64);
  REQUIRE(running.background_busy);
  REQUIRE(running.busy_worker == "sql");

  // The key press acknowledges the cancellation: `press` drains the workers and
  // applies the outcome, so when it returns the operation is settled and the
  // status says what happened.
  const auto start = std::chrono::steady_clock::now();
  app.press(Event::CtrlC);
  const double acknowledged_ms = elapsed_ms(start, std::chrono::steady_clock::now());

  const auto after = app.snapshot();
  std::cout << "[budget] cancellation acknowledged in " << acknowledged_ms << " ms\n";
  REQUIRE_FALSE(after.background_busy);
  REQUIRE(after.status.find("Cancelled") == 0);
  // The interrupted statement published nothing.
  REQUIRE_FALSE(after.query_executed);
  REQUIRE(after.query_rows == 0);
  REQUIRE(acknowledged_ms <= 2000.0);
  app.set_worker_gate(nullptr);
  app.press(Event::F10);
}
