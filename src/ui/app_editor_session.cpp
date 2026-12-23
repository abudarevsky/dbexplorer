// The edit session: cell edits, row insertion and deletion, commit and rollback,
// the export/import runs and the guarded exit.
//
// Separated from the controller and from the drawing units because this is the
// part that writes: it owns the transaction the grid edits happen in.
#include "dbexplorer/ui/app.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <ftxui/component/app.hpp>
#include <ftxui/component/event.hpp>

#include "app_internal.hpp"
#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/sqlite_database.hpp"

namespace dbexplorer::ui {

namespace {

// Runs the post-transfer seam under the contract documented at
// `App::set_post_transfer_hook`: null in production, run on this (transferring)
// thread, and required not to block or to throw. A hook that throws anyway is
// contained here on purpose. Outside this function its only destination is the
// worker's task guard (`src/ui/background_worker.cpp`), which swallows it -- and
// the task stops there, so the transfer result it already holds would never be
// posted or reported: committed rows and published files would go unannounced.
// The failure is therefore turned into a warning on the result instead, which
// keeps the outcome on its way to the main thread and keeps the thrown hook from
// disappearing without a trace.
void run_post_transfer_hook(const std::function<void(std::size_t)>& hook,
                            services::TransferResult& result) {
  if (!hook) return;
  try {
    hook(result.rows);
  } catch (const std::exception& error) {
    result.warnings.push_back(std::string{"The post-transfer hook threw: "} + error.what());
  } catch (...) {
    result.warnings.push_back("The post-transfer hook threw an exception with no message");
  }
}

}  // namespace


std::string App::mutation_failure_suffix(std::size_t previous_pending) {
  if (!editor_->rollback_notice().empty()) {
    const std::string notice = editor_->rollback_notice();
    editor_->clear_rollback_notice();
    return ". " + notice;
  }
  if (editor_->pending_count() > previous_pending) return std::string{};
  if (previous_pending == 0) return std::string{};
  return " (earlier pending changes are untouched)";
}


bool App::identity_matches_current(const services::RowIdentity& identity) const {
  if (!has_selection() || !selection_is_data_bearing()) return false;
  return identity.table == current_table();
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
  if (!identity_matches_current(*row_identity_)) {
    set_status("The displayed page is not bound to " + current_table() +
               "; refresh the object list (F5) before editing");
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
  const auto keys =
      editor_->identity_values_for_row(*row_identity_, page_columns(), row);
  if (!keys.has_value()) {
    set_status("Row cannot be edited: a key column is missing or NULL in this row");
    return;
  }
  // BLOB cells are refused here rather than edited: the prompt can only produce
  // text, so accepting one would store a placeholder instead of the payload.
  if (value.type() == database::SqlType::Blob) {
    set_status(value.blob_description() +
               " cannot be edited here: writing it back would store text instead of "
               "the original bytes");
    return;
  }
  const std::string initial =
      value.is_null() ? std::string{} : value.to_display_string();
  pending_cell_edit_ = CellEditTarget{current_table(), *row_identity_, *keys, column, value,
                                      initial};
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
    // The new row is inside the open transaction, and the grid reads that same
    // transaction: the count has to describe it now, not after the commit, or
    // the row is on the page but unreachable by paging.
    invalidate_pending_write_counts();
    reload_page();
    selected_row_ = static_cast<int>(page_.rows.size()) - 1;
    set_status("New row added - press F4 to fill in the cells, Ctrl+S to commit");
  } catch (const database::DatabaseError& error) {
    // The failed insert is normally undone by its own savepoint. When the backend
    // rolled the whole transaction back instead, the notice says so.
    set_status(std::string{"Insert failed: "} + explain(error.what()) +
               mutation_failure_suffix(previous_pending));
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
  if (!identity_matches_current(*row_identity_)) {
    set_status("The displayed page is not bound to " + current_table() +
               "; refresh the object list (F5) before deleting");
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
    // A session with nothing pending is a leftover of a mutation that failed
    // before changing anything. Closing it releases the lock and stops it from
    // blocking SQL, instead of reporting "nothing to save" forever.
    try {
      editor_->rollback();
      set_status("Closed the empty edit session: nothing had been changed");
    } catch (const database::DatabaseError& error) {
      set_status(std::string{"Could not close the empty edit session: "} + explain(error.what()));
    }
    return;
  }
  try {
    const std::size_t count = editor_->pending_count();
    // Captured before the commit clears it: the session knows which tables its
    // writes touched, so exactly those counts go instead of all of them.
    const std::vector<std::string> written = editor_->pending_tables();
    editor_->commit();
    for (const auto& table : written) invalidate_counts_after_write(table);
    reload_page();
    set_status("Saved " + std::to_string(count) + " change(s)");
  } catch (const database::DatabaseError& error) {
    // A failed COMMIT can leave the transaction open or roll it back; report what
    // the connection actually says rather than assuming either outcome.
    const std::string state =
        database_->in_transaction() ? " The transaction is still open on the connection."
                                    : " The connection has no open transaction.";
    set_status(std::string{"Save failed: "} + explain(error.what()) + state);
    if (!editor_->rollback_notice().empty()) {
      set_status(editor_->rollback_notice());
      editor_->clear_rollback_notice();
    }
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
  // Rolled back means the rows the count described are gone again, so the count
  // is dropped rather than reused for the page being reloaded.
  schema_cache_->invalidate_row_counts();
  reload_page();
  set_status("Changes rolled back");
}

// Ends the SQL session's transaction. Since T18 that session lives on the SQL
// worker's own connection, so settling is a task submitted to that worker --
// the same live session a previous BEGIN ran on -- and the answer comes back
// through the mailbox and is applied on this thread. `commit` decides the
// outcome; whatever happens, the status says what the backend did.
//
// This holds no exit authority. Settling is an ordinary SQL-view operation; the
// caller that owns the quit decision decides whether the app may leave. The
// return value answers exactly one question: is the session free of a
// transaction afterwards?
bool App::settle_connection_transaction(bool commit) {
  if (!sql_session_transaction_open_) return true;
  // The session's worker must be idle to settle it. If something is still
  // running there, cancel it first: a cancellation never settles another
  // owner's transaction, and an unsettled session cannot be answered here.
  if (sql_worker_->busy()) {
    sql_worker_->cancel();
    if (!sql_worker_->wait_idle(std::chrono::seconds(30))) {
      set_status("Settlement refused: the running SQL operation did not settle");
      return false;
    }
    apply_posted_results();
  }
  last_settle_result_.reset();
  // The task may reach nothing but what is captured here -- the mailbox and the
  // applier -- because a task can outlive `~App()` when its shutdown deadline
  // expires. It carries no `this`; `this` lives only inside `publish`, which the
  // mailbox runs on the main thread or drops.
  const std::shared_ptr<Mailbox> mailbox = mailbox_;
  std::function<void(bool, SettleResult)> publish =
      [this](bool commit_request, SettleResult result) {
        apply_settle_result(commit_request, std::move(result));
      };
  if (!sql_worker_->submit([mailbox, publish, commit](database::SqliteDatabase* db) {
        SettleResult result;
        if (db == nullptr) {
          result.error = "The SQL worker connection is not available";
        } else if (!db->in_transaction()) {
          result.not_open = true;
        } else {
          try {
            db->execute(commit ? "COMMIT" : "ROLLBACK");
          } catch (const std::exception& error) {
            result.error = error.what();
          }
          result.still_open = db->in_transaction();
        }
        post_to_main(mailbox, [publish, commit, result] { publish(commit, result); });
      })) {
    set_status("Settlement refused: the SQL worker is busy");
    return false;
  }
  if (!sql_worker_->wait_idle(std::chrono::seconds(30))) {
    set_status("Settlement refused: the SQL worker did not settle");
    return false;
  }
  apply_posted_results();
  // The apply step updated the cached session state; that cache is the answer.
  return !sql_session_transaction_open_;
}

void App::apply_settle_result(bool commit, SettleResult result) {
  // Main thread only: this is where the session state and the status change.
  last_settle_result_ = result;
  if (result.not_open) {
    sql_session_transaction_open_ = false;
    sync_connection_transaction_state();
    return;
  }
  if (!result.error.empty()) {
    // A deferred foreign key, for example, makes COMMIT fail and leaves the
    // transaction open: both facts are reported, and the exit stays refused.
    set_status(std::string{commit ? "Commit failed: " : "Rollback failed: "} +
               explain(result.error));
    sql_session_transaction_open_ = result.still_open;
    sync_connection_transaction_state();
    return;
  }
  if (result.still_open) {
    set_status(commit ? "The transaction is still open after COMMIT"
                      : "The transaction is still open after ROLLBACK");
    sql_session_transaction_open_ = true;
    sync_connection_transaction_state();
    return;
  }
  sql_session_transaction_open_ = false;
  sync_connection_transaction_state();
  // The script that opened this transaction could have written to any table, and
  // a rollback removes rows a count may still describe, so no remembered count
  // survives either outcome. Dropped *before* the reload, which would otherwise
  // re-measure and re-remember a count of the wrong snapshot.
  schema_cache_->invalidate_row_counts();
  // Anything still pending on the session is gone; the page has to be read
  // again rather than keep showing pre-transaction rows. Reload *before* the
  // message, because reloading clears the status line.
  if (has_selection()) reload_page();
  set_status(commit ? "Committed the open SQL transaction"
                    : "Rolled back the open SQL transaction");
}


void App::request_exit() {
  // Quit while an operation is running: cancel it and wait for it to settle
  // before anything is asked. A cancelled operation publishes nothing, so what
  // remains to ask about is only work that is genuinely still pending.
  if (!cancel_busy_operations()) {
    set_status("Quit cancelled: a background operation did not settle");
    return;
  }
  // A worker that finished since the last frame has already posted its result;
  // it is applied here, on this thread, before the question is asked. Without
  // this the session would be judged on stale state: a just-completed operation
  // -- and the transaction it left open -- would be dropped by the exit instead
  // of being asked about. Idempotent: cancel_busy_operations() already applied
  // anything a cancellation produced, so this is a no-op on that path.
  apply_posted_results();
  // Grid work first: it is the most likely thing the user means.
  if (editor_->has_pending_changes()) {
    exit_pending_request_ = true;
    ask_confirm("Quit with " + std::to_string(editor_->pending_count()) +
                    " unsaved change(s)? y = commit, n = discard",
                ConfirmAction::QuitWithPendingChanges);
    return;
  }
  grant_exit_or_next_guard();
}

bool App::grant_exit_or_next_guard() {
  // A script that ran `BEGIN` without `COMMIT` leaves a transaction on the SQL
  // session's connection. Exiting without asking would roll it back silently.
  if (sql_session_transaction_open_) {
    exit_pending_request_ = true;
    ask_confirm("The connection holds an open SQL transaction. "
                "y = COMMIT it, n = roll it back and quit",
                ConfirmAction::QuitWithOpenTransaction);
    return false;
  }
  exit_confirmed_ = true;
  return true;
}

// The screen is left only when the exit was actually accepted, so a failed
// commit keeps the session (and its unsaved work) alive.
void App::maybe_exit(ftxui::App& screen) {
  if (settle_exit()) screen.Exit();
}


bool App::settle_exit() {
  if (!exit_confirmed_) return false;
  exit_confirmed_ = false;
  if (editor_ != nullptr) {
    // Pending work is settled by the confirmation flow before this point, so an
    // empty transaction is the only thing left: release it so the write lock
    // goes away immediately instead of waiting for the destructor.
    if (editor_->in_transaction() && !editor_->has_pending_changes()) {
      // Nothing was written, so there is nothing to invalidate: the rows are as
      // they were when the page was read.
      editor_->discard_pending();
    }
    if (editor_->has_pending_changes()) {
      set_status("Quit cancelled: unsaved changes are still pending");
      return false;
    }
  }
  // The exit is granted: cancel and join every worker, and let each close its
  // own connection on its own thread, before the session ends. Nothing that
  // touches a connection or a receiver outlives this point.
  shutdown_background_workers();
  exit_requested_ = true;
  return true;
}

// Only for a disconnected terminal: no answer is possible, so release pending
// work without an unattended commit. Run on the UI thread, not in the watcher.
void App::abandon_session() {
  if (editor_ != nullptr && (editor_->in_transaction() || editor_->has_pending_changes())) {
    // The pending work is discarded, so the rows a remembered count described are
    // gone; the counts go with them.
    invalidate_pending_write_counts();
    editor_->discard_pending();
  }
  if (sql_session_transaction_open_) {
    settle_connection_transaction(false);
  }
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
  // The import runs on the transfer worker, on that worker's own connection.
  // Cancellation reaches it three times over: the service checks its token
  // between records, once more before COMMIT, and the worker's SQLite progress
  // handler interrupts whatever statement is running. A cancellation that beats
  // the commit commits nothing; one that arrives after COMMIT is reported as the
  // committed rows it is, never as an import that was undone.
  const std::string table = current_table();
  // The progress hook is copied here instead of being read from the app: the
  // hook runs on the transferring thread, which can outlive `~App()`.
  const auto progress_hook = transfer_progress_hook_;
  // The post-transfer seam is copied the same way, for the same reason.
  const auto post_transfer_hook = post_transfer_hook_;
  services::CsvImportOptions options;
  options.cancellation = transfer_worker_->token();
  options.on_progress = [progress_hook](std::size_t rows_attempted) {
    if (progress_hook) progress_hook(rows_attempted);
  };
  const auto open_error = transfer_worker_->open_error();
  if (!open_error.empty()) {
    set_status("Transfer worker connection failed: " + open_error);
    return;
  }
  // `mailbox`, `options` (with its cancellation token) and `publish` are the
  // whole of what the task may reach; it carries no `this`.
  const std::shared_ptr<Mailbox> mailbox = mailbox_;
  std::function<void(std::string, services::TransferResult, bool)> publish =
      [this](std::string imported_table, services::TransferResult result, bool cancelled) {
        apply_import_result(std::move(imported_table), std::move(result), cancelled);
      };
  if (!transfer_worker_->submit(
          [mailbox, publish, table, source, options, post_transfer_hook](
              database::SqliteDatabase* db) {
        services::TransferResult result;
        if (db == nullptr) {
          result.warnings.push_back("The transfer worker connection is not available");
        } else {
          try {
            services::ExportService service(*db);
            result = service.csv_to_table(table, source, options);
          } catch (const std::exception& error) {
            result.warnings.push_back(error.what());
          }
        }
        // The seam's hold point, and null in production. Everything above has
        // returned: for a successful import the COMMIT has already run, so the
        // rows are in the database and no cancellation from here can undo them.
        // A throwing hook is contained and reported, never allowed to take this
        // result with it.
        run_post_transfer_hook(post_transfer_hook, result);
        const bool cancelled = options.cancellation->cancelled();
        post_to_main(mailbox, [publish, table, result, cancelled] {
          publish(table, std::move(result), cancelled);
        });
      })) {
    set_status("A background operation is already running; wait for it or cancel it");
    return;
  }
  set_status("Importing " + source.filename().string() + "...");
}

void App::apply_import_result(const std::string& table,
                              services::TransferResult result, bool cancelled) {
  // Main thread only.
  // The import wrote to the selected table, and a trigger or a foreign key
  // hanging off it can write elsewhere, so what that write can reach is dropped
  // rather than only the table itself. (A cancelled import committed nothing,
  // but dropping the counts is still the truthful move: the attempt may have
  // touched pages whose counts were cached.)
  invalidate_counts_after_write(table);
  // The message is derived from what the transfer did -- the result -- and the
  // worker's flag only adds a fact about the request. Reading the flag on its own
  // is what made a committed import look like nothing happened: a cancellation
  // that lands after COMMIT cannot undo it, and telling the user nothing was
  // committed invites a retry that duplicates the very rows already stored.
  if (result.rows > 0) {
    reload_page();
    if (cancelled || result.cancelled_after_commit) {
      set_status("Import committed " + std::to_string(result.rows) +
                 " row(s) before the cancellation arrived: nothing was rolled back, "
                 "so importing the file again would duplicate them");
    } else {
      set_status("Imported " + std::to_string(result.rows) + " row(s)");
    }
    return;
  }
  if (result.cancelled) {
    reload_page();
    set_status("Import cancelled: nothing was committed (" +
               std::to_string(result.rows_attempted) + " row(s) attempted)");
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
  // The export runs on the transfer worker. The page it writes is captured here,
  // on the main thread: a worker never reads main-thread state, and the page on
  // screen is exactly what the user asked to export. Table streaming reads the
  // database through the worker's own connection.
  const auto page = export_source();
  const std::string table = current_table();
  const bool from_query = view_ == View::Editor && export_source_is_query_;
  services::ExportOptions worker_options = options;
  worker_options.cancellation = transfer_worker_->token();
  // Copied, not read from the app: this hook runs on the transferring thread.
  const auto progress_hook = transfer_progress_hook_;
  const auto post_transfer_hook = post_transfer_hook_;
  worker_options.on_progress = [progress_hook](std::size_t rows_written) {
    if (progress_hook) progress_hook(rows_written);
  };
  const auto open_error = transfer_worker_->open_error();
  if (!open_error.empty()) {
    set_status("Transfer worker connection failed: " + open_error);
    return;
  }
  // Same rule as the import: the mailbox, `worker_options` (with its
  // cancellation token) and `publish` are all the task may reach.
  const std::shared_ptr<Mailbox> mailbox = mailbox_;
  std::function<void(std::filesystem::path, services::TransferResult, bool)> publish =
      [this](std::filesystem::path export_target, services::TransferResult result,
             bool cancelled) {
        apply_export_result(std::move(export_target), std::move(result), cancelled);
      };
  if (!transfer_worker_->submit(
          [mailbox, publish, target, selection, page, table, from_query,
           worker_options, post_transfer_hook](database::SqliteDatabase* db) {
            services::TransferResult result;
            if (db == nullptr) {
              result.warnings.push_back("The transfer worker connection is not available");
            } else {
              try {
                services::ExportService service(*db);
                if (selection == 0) {
                  result = service.write_csv(page, target, worker_options);
                } else if (selection == 1) {
                  result = service.write_json(page, target, worker_options);
                } else if (from_query) {
                  // A query result has no table to stream from; the page in hand
                  // is all there is, and it is what the user saw.
                  result = service.write_csv(page, target, worker_options);
                } else {
                  result = service.table_to_csv(table, target, 0, worker_options);
                }
              } catch (const std::exception& error) {
                result.warnings.push_back(error.what());
              }
            }
            // The seam's hold point, and null in production. The export has
            // returned: for a published file the rename has already run, so the
            // bytes are on disk and no cancellation from here can un-publish
            // them. A throwing hook is contained and reported, never allowed to
            // take this result with it.
            run_post_transfer_hook(post_transfer_hook, result);
            const bool cancelled = worker_options.cancellation->cancelled();
            post_to_main(mailbox, [publish, target, result, cancelled] {
              publish(target, std::move(result), cancelled);
            });
          })) {
    set_status("A background operation is already running; wait for it or cancel it");
    return;
  }
  set_status("Exporting to " + target.filename().string() + "...");
}

void App::apply_export_result(const std::filesystem::path& target,
                              services::TransferResult result, bool cancelled) {
  // Main thread only.
  //
  // The message is derived from what the transfer did -- the result -- and the
  // worker's cancellation flag only adds a fact about the request. Reading the
  // flag on its own is what described a published file as "nothing was
  // published": a cancellation that lands once the publication step has run
  // cannot un-publish anything, and the user then has no way to learn that the
  // file exists.
  if (result.published) {
    // A file is on disk. What the worker's flag says about a cancellation is a
    // fact about the request, and it can never turn this branch into "nothing
    // was published": the claim is derived from `published`, not from the flag.
    const bool something_to_say =
        result.cancelled_after_publish || cancelled || !result.warnings.empty();
    if (!something_to_say) {
      set_status("Exported " + std::to_string(result.rows) + " row(s) to " +
                 target.filename().string());
      return;
    }
    // Published *and* something to say: a cleanup error, or a cancellation that
    // arrived too late to be honoured. `describe_transfer_outcome` states every
    // one of those facts, with the path and the row count, and never claims that
    // nothing was published about a file that exists.
    std::string message = services::describe_transfer_outcome(result);
    if (cancelled && !result.cancelled_after_publish) {
      // The flag was set after the publication rename, so the service never saw
      // it and could not record `cancelled_after_publish` itself. The user still
      // has to be told the request arrived -- next to the file that is there,
      // never instead of it.
      message += " A cancellation arrived after the file was published" +
                 std::string{" and could not be honoured"};
    }
    set_status(message);
    return;
  }
  if (result.cancelled || cancelled) {
    // Nothing became visible -- the branch above has already returned for every
    // published result -- so this is the honest "nothing was published": the
    // target keeps whatever it had before.
    set_status("Export cancelled: nothing was published (" +
               std::to_string(result.rows) + " row(s) had been written)");
    return;
  }
  if (result.warnings.empty()) {
    set_status("Exported " + std::to_string(result.rows) + " row(s) to " +
               target.filename().string());
    return;
  }
  const std::string reason = result.warnings.front();
  // The service returns the *kind* of refusal, and only an ordinary existing
  // destination is a question: the open database, its sidecars and the
  // caller-protected paths are refusals that no answer could make safe, so they
  // must not become a confirmation the user could accept. The status text is
  // never matched for this, because a message that reads similarly must not
  // become a permission.
  if (result.overwrite_requested && result.refusal == services::TargetRefusal::Exists) {
    ask_confirm("Overwrite the existing file " + target.filename().string() + "?",
                ConfirmAction::OverwriteExport);
    pending_export_target_ = target;
    set_status(reason);
    return;
  }
  // A refusal (a protected target) and an ordinary failure are stated differently:
  // one could not be answered by the user, the other may be worth retrying.
  const std::string prefix =
      result.refusal == services::TargetRefusal::None ? "Export failed: " : "Export refused: ";
  set_status(prefix + services::describe_transfer_outcome(result));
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
      // Everything the edit acts on was captured when the prompt opened.
      const auto target = pending_cell_edit_;
      pending_cell_edit_.reset();
      if (!target.has_value()) return;
      if (!row_identity_.has_value() || selected_row_ < 0) return;
      // The prompt was opened for a row of one table; if the object list changed
      // while it was open, the answer must not be applied to another table.
      if (!identity_matches_current(*row_identity_) || target->table != current_table()) {
        set_status("The displayed page changed while the prompt was open; the edit was not "
                   "applied");
        return;
      }
      if (selected_row_ >= static_cast<int>(page_.rows.size())) return;
      if (selected_column_ < 0 ||
          static_cast<std::size_t>(selected_column_) >= page_.columns.size()) return;
      const auto& row = page_.row(static_cast<std::size_t>(selected_row_));
      const std::string column = page_.columns[static_cast<std::size_t>(selected_column_)].name;
      if (column != target->column) {
        set_status("The selected cell changed while the prompt was open; the edit was not "
                   "applied");
        return;
      }
      const auto current_keys =
          editor_->identity_values_for_row(*row_identity_, page_columns(), row);
      if (!current_keys.has_value() || *current_keys != target->keys) {
        set_status("The row changed while the prompt was open; the edit was not applied");
        return;
      }

      // A prompt the user did not change must not rewrite anything: the display
      // string is not a serialization (a BLOB placeholder, a rounded REAL).
      if (text == target->prefilled) {
        set_status("Value unchanged: nothing was written");
        return;
      }

      const bool is_key_column = std::find(target->identity.columns.begin(),
                                           target->identity.columns.end(),
                                           column) != target->identity.columns.end();
      database::SqlValue value;
      if (!text.empty()) {
        // Typed text is bound as text and the column's SQLite affinity decides the
        // stored type; no type is guessed from the content.
        value = database::SqlValue{text};
      }
      // Empty means NULL by design, except for a key column: a row without its
      // key can no longer be addressed, so that edit is refused.
      if (text.empty() && is_key_column) {
        set_status("A key column cannot be set to NULL: the row would lose its identity");
        return;
      }
      const std::size_t previous_pending = editor_->pending_count();
      try {
        editor_->update_value(target->table, target->identity, target->keys, column, value);
        // A typed value can make the current filter match a different set of
        // rows, so the remembered count for the filter has to go with the write.
        invalidate_pending_write_counts();
        reload_page();
        set_status("Cell updated - Ctrl+S to commit, Ctrl+Z to discard");
      } catch (const database::DatabaseError& error) {
        set_status(std::string{"Update failed: "} + explain(error.what()) +
                   mutation_failure_suffix(previous_pending));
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
  if (action == ConfirmAction::QuitWithPendingChanges) {
    exit_pending_request_ = false;
  }

  switch (action) {
    case ConfirmAction::DeleteRow:
      if (accept) {
        // The row to delete was captured when the dialog was opened.
        if (!pending_identity_.has_value() || pending_delete_keys_.empty()) {
          set_status("Nothing selected to delete");
          return;
        }
        // The dialog acted on the captured identity; if the browser now shows a
        // different object, that row is not this one.
        if (!identity_matches_current(*pending_identity_)) {
          set_status("Delete cancelled: the displayed object changed while the dialog was open");
          pending_identity_.reset();
          pending_delete_keys_.clear();
          return;
        }
        const std::size_t previous_pending = editor_->pending_count();
        try {
          editor_->delete_row(current_table(), *pending_identity_, pending_delete_keys_);
          invalidate_pending_write_counts();
          selected_row_ = std::clamp(selected_row_, 0,
                                     std::max<int>(0, static_cast<int>(page_.rows.size()) - 2));
          reload_page();
          set_status("Row deleted - Ctrl+S to commit, Ctrl+Z to discard");
        } catch (const database::DatabaseError& error) {
          set_status(std::string{"Delete failed: "} + explain(error.what()) +
                     mutation_failure_suffix(previous_pending));
        }
        pending_identity_.reset();
        pending_delete_keys_.clear();
      }
      return;
    case ConfirmAction::RollbackChanges:
      if (accept) rollback_changes();
      return;
    case ConfirmAction::RollbackOpenTransaction:
      if (accept) {
        settle_connection_transaction(false);
      } else {
        set_status("The open transaction was left alone");
      }
      return;
    case ConfirmAction::QuitWithOpenTransaction: {
      exit_pending_request_ = false;
      // The answer is in, so this is the one place a quit may be granted over a
      // connection-held transaction -- and only once the backend really closed
      // it. A refusal or a stuck transaction keeps the session alive.
      if (settle_connection_transaction(accept)) {
        exit_confirmed_ = true;
      } else if (!accept) {
        set_status("Quit cancelled: the transaction could not be rolled back");
      }
      return;
    }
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
      exit_pending_request_ = false;
      if (accept) {
        commit_changes();
        // Only a successful save (or an already clean editor) may exit; a
        // deferred foreign key or a locked database keeps the session open.
        if (editor_->has_pending_changes()) {
          set_status("Quit cancelled: the save did not complete");
          return;
        }
        // The grid is clean, but another owner may still hold work: the exit
        // is granted only after every guard has been answered.
        grant_exit_or_next_guard();
      } else {
        rollback_changes();
        if (editor_->in_transaction()) {
          set_status("Quit cancelled: the changes could not be discarded");
          return;
        }
        grant_exit_or_next_guard();
      }
      return;
  }
}


}  // namespace dbexplorer::ui
