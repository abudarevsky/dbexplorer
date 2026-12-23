// Background operation plumbing (T18): the worker owners, the mailbox that
// brings their results back to the main thread, and the dispatch/apply pairs
// for SQL scripts, transfers and database checks.
//
// The ownership contract in one paragraph: every long operation runs on a
// dedicated worker that owns its thread and its `sqlite3` connection; the
// connection is opened and closed on that thread and is never touched from the
// main thread; cancellation is a flag the connection's SQLite progress handler
// polls, so a running statement is interrupted without any thread touching the
// connection; results are closures posted to a mailbox and applied here, on the
// main thread, so every UI state change and every published result happens on
// exactly one thread.
//
// The lifetime half of that contract is what keeps shutdown safe. A worker's
// shutdown wait is bounded, and a task that ignores cancellation for the whole
// budget is detached and finishes on its own thread -- so a worker can still be
// running after `~App()` has begun. Two rules make that harmless:
//
// - a submitted task touches nothing the app owns. It reads the connection it
//   was handed and whatever it captured at submit time -- the mailbox, the
//   worker's cancellation token, the connection's error text -- and it delivers
//   through that captured mailbox. `this` appears only inside the closure it
//   posts, never in code the worker runs.
// - the mailbox is a shared control block the task carries a copy of, so it
//   outlives the app, and it is retired before the app starts to be destroyed.
//   A result that arrives after retirement is counted as dropped and discarded;
//   queued results are discarded unread. No closure is ever run against an app
//   that is being destroyed.

#include <chrono>
#include <stdexcept>
#include <utility>

#include "dbexplorer/database/sqlite_database.hpp"
#include "dbexplorer/services/database_service.hpp"
#include "dbexplorer/services/export_service.hpp"
#include "dbexplorer/services/query_service.hpp"
#include "dbexplorer/ui/app.hpp"
#include "app_internal.hpp"

namespace dbexplorer::ui {

// --- the workers -------------------------------------------------------------

std::vector<BackgroundWorker*> App::all_workers() {
  std::vector<BackgroundWorker*> workers;
  if (sql_worker_) workers.push_back(sql_worker_.get());
  if (transfer_worker_) workers.push_back(transfer_worker_.get());
  if (check_worker_) workers.push_back(check_worker_.get());
  return workers;
}

bool App::background_busy() const {
  for (const auto* worker : {sql_worker_.get(), transfer_worker_.get(), check_worker_.get()}) {
    if (worker != nullptr && worker->busy()) return true;
  }
  return false;
}

void App::set_worker_gate(std::function<void(const std::string&)> gate) {
  worker_gate_ = std::move(gate);
  for (auto* worker : all_workers()) worker->set_gate(worker_gate_);
}

bool App::worker_gate_armed() const {
  return worker_gate_ != nullptr;
}

void App::set_transfer_progress_hook(std::function<void(std::size_t)> hook) {
  transfer_progress_hook_ = std::move(hook);
}

void App::set_post_transfer_hook(std::function<void(std::size_t)> hook) {
  post_transfer_hook_ = std::move(hook);
}

// --- the mailbox -------------------------------------------------------------

void App::Mailbox::post(std::function<void()> task) {
  std::function<void()> wake;
  {
    std::lock_guard lock(mutex);
    if (retired) {
      // The app is gone or going: this result has nowhere to be applied, so it
      // is counted and thrown away instead of being queued for a session that
      // no longer exists. Nothing about the app is touched here.
      if (record != nullptr) record->note_dropped(1);
      return;
    }
    tasks.push_back(std::move(task));
    if (record != nullptr) record->note_posted();
    wake = this->wake;
  }
  if (wake) {
    // Called from a worker thread: `wake` pokes the screen loop so the posted
    // result is applied on the next frame without waiting for a key.
    wake();
  }
}

void App::Mailbox::retire() {
  std::lock_guard lock(mutex);
  if (retired) return;
  retired = true;
  if (record != nullptr) record->note_dropped(tasks.size());
  // Queued results belong to a session that is ending: dropping them is what
  // makes "no closure runs against a destroying app" a fact rather than a
  // hope. Destroying a queued closure never runs it -- it holds data and a raw
  // pointer that is only ever read if the closure is called.
  tasks.clear();
  wake = nullptr;
}

void App::Mailbox::set_wake(std::function<void()> wake_function) {
  std::lock_guard lock(mutex);
  wake = std::move(wake_function);
}

void App::post_to_main(const std::shared_ptr<Mailbox>& mailbox, std::function<void()> task) {
  // The mailbox carries its own lifetime, so this is safe from a worker thread
  // whose app has already been retired -- and after retirement it drops the
  // result instead of delivering it.
  mailbox->post(std::move(task));
}

void App::apply_posted_results() {
  std::vector<std::function<void()>> ready;
  std::shared_ptr<BackgroundDeliveryRecord> record;
  {
    std::lock_guard lock(mailbox_->mutex);
    // A retired mailbox is never drained: whatever it still holds was discarded
    // on the way in and must stay undelivered.
    if (mailbox_->retired) return;
    if (mailbox_->tasks.empty()) return;
    record = mailbox_->record;
    ready.swap(mailbox_->tasks);
  }
  last_result_apply_thread_ = std::this_thread::get_id();
  for (auto& task : ready) task();
  if (record != nullptr) record->note_applied(ready.size());
}

bool BackgroundDeliveryRecord::wait_for_dropped(std::size_t count,
                                                std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  return dropped_cv_.wait_for(lock, timeout, [this, count] { return dropped_.load() >= count; });
}

std::shared_ptr<BackgroundDeliveryRecord> App::background_delivery_record() const {
  return mailbox_->record;
}

void App::set_shutdown_settle_timeout(std::chrono::milliseconds timeout) {
  shutdown_settle_timeout_ = timeout;
}

void App::drain_background(int timeout_ms) {
  // Wait for every worker to settle, then apply everything they posted. A
  // worker that does not settle inside the timeout is a defect -- cancellation
  // bounds every operation -- so it is reported, not waited out forever.
  for (auto* worker : all_workers()) {
    if (!worker->wait_idle(std::chrono::milliseconds(timeout_ms))) {
      throw std::runtime_error("background worker '" + worker->name() +
                               "' did not settle within " + std::to_string(timeout_ms) + " ms");
    }
  }
  apply_posted_results();
}

// --- cancel and shutdown -----------------------------------------------------

bool App::cancel_busy_operations() {
  bool any_busy = false;
  for (auto* worker : all_workers()) {
    if (worker->busy()) {
      worker->cancel();
      any_busy = true;
    }
  }
  if (!any_busy) return true;
  set_status("Cancelling the running operation...");
  return settle_busy_operations();
}

bool App::settle_busy_operations() {
  for (auto* worker : all_workers()) {
    if (!worker->wait_idle(std::chrono::seconds(30))) return false;
  }
  apply_posted_results();
  return true;
}

void App::request_cancellation() {
  // No waiting here: the caller may be a worker thread (a progress hook), and
  // joining itself would deadlock. The flag is all a running operation needs.
  for (auto* worker : {sql_worker_.get(), transfer_worker_.get(), check_worker_.get()}) {
    if (worker != nullptr && worker->busy()) worker->cancel();
  }
}

bool App::cancellation_requested() const {
  for (const auto* worker : {sql_worker_.get(), transfer_worker_.get(), check_worker_.get()}) {
    if (worker != nullptr && worker->cancel_requested()) return true;
  }
  return false;
}

bool App::workers_idle(int timeout_ms) {
  // Waits for the workers to finish without applying anything: a test seam that
  // separates "the worker is done" from "the UI has seen the result".
  for (auto* worker : all_workers()) {
    if (!worker->wait_idle(std::chrono::milliseconds(timeout_ms))) return false;
  }
  return true;
}

std::thread::id App::last_result_apply_thread() const { return last_result_apply_thread_; }

void App::shutdown_background_workers() {
  // Retire first, before anything is cancelled or waited for: from this point
  // on a result a worker delivers has nowhere to be applied, so the app cannot
  // be reached through the mailbox even by a task that is still running. This
  // is the step that makes the detached path below safe.
  mailbox_->retire();
  // Then every worker: cancelled, its running task settles, its connection
  // closes on its own thread and the thread is joined -- normally. The wait is
  // bounded by `shutdown_settle_timeout_`; a task that ignores cancellation for
  // that long is detached and finishes on its own thread, holding only its own
  // captures and the mailbox, never this app.
  for (auto* worker : all_workers()) worker->shutdown(shutdown_settle_timeout_);
}

namespace {
std::string open_error_of_worker(BackgroundWorker* worker) {
  const std::string error = worker != nullptr ? worker->open_error() : std::string{};
  return error.empty() ? "The SQL worker connection is not available" : error;
}
}  // namespace

// --- SQL dispatch ------------------------------------------------------------

void App::execute_query() {
  if (grid_transaction_blocks("Running SQL")) return;
  submit_sql_job();
}

void App::submit_sql_job() {
  const std::string text = sql_buffer_.text();
  const auto policy = query_continue_on_error_ ? services::ScriptPolicy::ContinueOnError
                                               : services::ScriptPolicy::StopOnError;
  const auto open_error = sql_worker_->open_error();
  if (!open_error.empty()) {
    set_status("SQL worker connection failed: " + open_error);
    return;
  }
  // What the task may reach is decided here, on the main thread, and nothing
  // else: the mailbox to deliver through, the worker's cancellation token, the
  // connection's error text and the applier below. The task carries no `this`
  // at all -- the compiler refuses one -- because a task can outlive `~App()`
  // when its shutdown deadline expires. `this` lives only inside `publish`,
  // which the mailbox runs on the main thread or drops.
  const std::shared_ptr<Mailbox> mailbox = mailbox_;
  const auto cancellation = sql_worker_->token();
  const std::string unavailable = open_error_of_worker(sql_worker_.get());
  std::function<void(services::QueryOutcome, bool, bool)> publish =
      [this](services::QueryOutcome outcome, bool cancelled, bool session_transaction_open) {
        apply_sql_outcome(std::move(outcome), cancelled, session_transaction_open);
      };
  if (!sql_worker_->submit(
          [mailbox, cancellation, unavailable, publish, text, policy](
              database::SqliteDatabase* db) {
        // Runs on the worker thread, on the worker's own connection. The
        // session identity lives here: a BEGIN from an earlier action and this
        // script are the same live session, because it is the same connection.
        services::QueryOutcome outcome;
        bool session_transaction_open = false;
        if (db == nullptr) {
          outcome.errors.push_back(unavailable);
        } else {
          try {
            services::QueryService service(*db);
            outcome = service.run(text, policy);
          } catch (const std::exception& error) {
            outcome.errors.push_back(error.what());
          }
          session_transaction_open = db->in_transaction();
        }
        // Read from the captured token, not through the app's worker pointer:
        // whether cancellation was requested when the operation ended. A
        // cancelled run publishes nothing.
        const bool cancelled = cancellation->cancelled();
        post_to_main(mailbox, [publish, outcome = std::move(outcome), cancelled,
                               session_transaction_open] {
          publish(std::move(outcome), cancelled, session_transaction_open);
        });
          })) {
    set_status("A background operation is already running; wait for it or cancel it");
    return;
  }
  set_status("Running SQL...");
}

void App::apply_sql_outcome(services::QueryOutcome outcome, bool cancelled,
                            bool session_transaction_open) {
  // Everything below runs on the main thread: the only place UI state changes.
  sql_session_transaction_open_ = session_transaction_open;
  sync_connection_transaction_state();

  if (cancelled) {
    // A cancelled run publishes nothing: the results pane keeps what it had,
    // the history keeps what it had, and the status says exactly what happened.
    // Rows that were written before the interruption are real, so their counts
    // go; everything else about the cancelled operation stays unpublished.
    if (outcome.changes != 0) schema_cache_->invalidate_row_counts();
    query_errors_ = outcome.errors;
    std::string status = "Cancelled: the running statement was interrupted";
    if (outcome.changes != 0) {
      status += " (" + std::to_string(outcome.changes) + " row(s) changed before the interruption)";
    }
    if (session_transaction_open) {
      status += "; the SQL session's transaction is still open - Ctrl+S commits it, Ctrl+Z rolls it back";
    }
    set_status(status);
    return;
  }

  // A script can write to any table, and a trigger can write to more, so no
  // cached row count survives it.
  if (outcome.changes != 0) schema_cache_->invalidate_row_counts();
  query_statements_ = outcome.statements;
  query_attempted_ = outcome.attempted;
  query_statement_count_ = outcome.statements.size();
  query_changes_ = outcome.changes;
  query_elapsed_ms_ = outcome.elapsed_milliseconds;
  query_errors_ = outcome.errors;
  query_truncation_notice_.clear();
  // The pane marker describes the result that is on screen. A script whose first
  // statement was cut and whose last one fitted the budget shows a complete
  // result, so only the script-level fact keeps the earlier cut visible.
  if (outcome.truncated) {
    query_truncation_notice_ =
        "Result truncated: only the first " + std::to_string(outcome.result.rows.size()) + " row(s)" +
        (outcome.truncation_reason == "bytes" ? " fit the memory budget" : " are shown") +
        // The statement was drained to completion, so this is the exact remainder
        // and not a floor.
        (outcome.rows_dropped > 0 ? " (" + std::to_string(outcome.rows_dropped) + " more)" : "") +
        " — add LIMIT or raise the query budget";
  } else if (outcome.script_truncated) {
    query_truncation_notice_ =
        "An earlier statement of the script was truncated (" +
        std::to_string(outcome.script_rows_dropped) + " row(s) not shown)";
  }
  query_executed_ = true;
  apply_query_result(outcome.result, "");

  if (outcome.failed()) {
    set_status("Query failed: " + explain(query_errors_.front()));
    // A script that created or dropped objects leaves the object list stale, so
    // it is refreshed whenever part of the script did run. The relist notice (for
    // example that the displayed table was dropped) is more actionable than the
    // failure text, so it wins.
    if (outcome.succeeded > 0) {
      const std::string notice = refresh_objects_after_script();
      if (!notice.empty()) set_status(notice);
    }
    return;
  }
  history_->append(sql_buffer_.text());
  // A history problem must never stop the query the user just ran, so it is
  // reported instead of thrown or ignored. The notice is durable: the summary set
  // below does not replace it, and it clears as soon as a save works again.
  note_history_problem();
  const std::string relist_notice =
      outcome.succeeded > 0 ? refresh_objects_after_script() : std::string{};

  std::string summary = std::to_string(query_changes_) + " rows changed";
  if (query_result_.total_rows > 0) {
    summary = std::to_string(query_result_.total_rows) + " rows returned";
  }
  summary += " in " + format_milliseconds(outcome.elapsed_milliseconds) + " ms";
  if (outcome.truncated || outcome.script_truncated) {
    summary += "  (truncated: add LIMIT for the rest)";
  }
  if (outcome.statements.size() > 1) {
    summary += "  (" + std::to_string(outcome.succeeded) + "/" +
               std::to_string(outcome.statements.size()) + " statements)";
  }
  set_status(summary);
  // Something the user must know about the relist outranks the summary.
  if (!relist_notice.empty()) set_status(relist_notice);
}

// --- database info (integrity / exact counts) -------------------------------

void App::load_database_info() {
  submit_database_info_job();
}

void App::submit_database_info_job() {
  services::DatabaseService::Options options;
  options.exact_row_counts = database_info_exact_counts_;
  options.check_integrity = database_info_check_integrity_;
  const auto open_error = check_worker_->open_error();
  if (!open_error.empty()) {
    database_info_loaded_ = false;
    set_status("Check worker connection failed: " + open_error);
    return;
  }
  // Captured, never read through the app: the mailbox, the worker's
  // cancellation token and the applier (see `submit_sql_job` for why).
  const std::shared_ptr<Mailbox> mailbox = mailbox_;
  const auto cancellation = check_worker_->token();
  std::function<void(services::DatabaseStatistics, bool, std::string, bool)> publish =
      [this](services::DatabaseStatistics stats, bool loaded, std::string error, bool cancelled) {
        apply_database_info_result(std::move(stats), loaded, std::move(error), cancelled);
      };
  if (!check_worker_->submit(
          [mailbox, cancellation, publish, options](database::SqliteDatabase* db) {
        services::DatabaseStatistics stats;
        bool loaded = false;
        std::string error;
        if (db == nullptr) {
          error = "The check worker connection is not available";
        } else {
          try {
            services::DatabaseService service(*db);
            stats = service.collect(options);
            loaded = true;
          } catch (const std::exception& e) {
            error = e.what();
          }
        }
        const bool cancelled = cancellation->cancelled();
        post_to_main(mailbox, [publish, stats = std::move(stats), loaded, error, cancelled] {
          publish(std::move(stats), loaded, std::move(error), cancelled);
        });
      })) {
    set_status("A background operation is already running; wait for it or cancel it");
    return;
  }
  set_status(options.check_integrity ? "Integrity check requested"
                                     : "Measuring database statistics...");
}

void App::apply_database_info_result(services::DatabaseStatistics stats, bool loaded,
                                     std::string error, bool cancelled) {
  // Main thread only.
  if (cancelled) {
    set_status("Cancelled: the database measurement was interrupted");
    return;
  }
  if (!loaded) {
    database_info_loaded_ = false;
    set_status(std::string{"Error: "} + explain(error));
    return;
  }
  database_stats_ = std::move(stats);
  database_info_loaded_ = true;
  view_ = View::DatabaseInfo;
  info_scroll_ = 0;  // a fresh measurement opens at the top
  set_status(database_info_pending_status_);
}

}  // namespace dbexplorer::ui
