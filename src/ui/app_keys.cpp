// Keyboard routing: the per-view and per-overlay handlers, the shared dispatch
// and the screen loop. Kept apart from the drawing units so "what a key does" and
// "what a frame looks like" can be read separately.
#include "dbexplorer/ui/app.hpp"
#include "dbexplorer/ui/signal_watcher.hpp"
#include "dbexplorer/ui/table_layout.hpp"

#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

#include "app_internal.hpp"
#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::ui {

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
    if (confirm_action_ == ConfirmAction::QuitWithPendingChanges ||
        confirm_action_ == ConfirmAction::QuitWithOpenTransaction) {
      exit_pending_request_ = false;
      set_status("Quit cancelled");
    } else {
      // Cancelling any other dialog says so; silence would leave the user
      // wondering whether the action ran.
      set_status("Cancelled");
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
  // The panel scrolls when its list is longer than the terminal: every key
  // moves the window, and the pinned hint line never scrolls away.
  const int page_step = std::max(1, term_height_ - 6);
  if (event == ftxui::Event::ArrowUp) {
    info_scroll_ = std::max(0, info_scroll_ - 1);
    return true;
  }
  if (event == ftxui::Event::ArrowDown) {
    info_scroll_ += 1;
    return true;
  }
  if (event == ftxui::Event::PageUp) {
    info_scroll_ = std::max(0, info_scroll_ - page_step);
    return true;
  }
  if (event == ftxui::Event::PageDown) {
    info_scroll_ += page_step;
    return true;
  }
  if (event == ftxui::Event::Home) {
    info_scroll_ = 0;
    return true;
  }
  if (event == ftxui::Event::End) {
    info_scroll_ = 1 << 20;  // the renderer clamps to the real end
    return true;
  }
  if (event == ftxui::Event::F5) {
    // The measurement runs on the check worker; the message it reports belongs
    // to the result, applied on the main thread when it comes back.
    database_info_pending_status_ = "Statistics refreshed";
    load_database_info();
    return true;
  }
  if (event == ftxui::Event::Character('c')) {
    // Counting every table is a scan; it is something the user asks for.
    database_info_exact_counts_ = true;
    database_info_pending_status_ = "Row counts measured";
    load_database_info();
    return true;
  }
  if (event == ftxui::Event::Character('i')) {
    // An integrity check reads the whole database file.
    database_info_check_integrity_ = true;
    database_info_pending_status_ = "Integrity check requested";
    load_database_info();
    return true;
  }
  return true;
}


bool App::handle_inspect_event(const ftxui::Event& event) {
  const int step = event == ftxui::Event::PageUp || event == ftxui::Event::PageDown
                       ? std::max(1, term_height_ - 5)
                       : 1;
  if (event == ftxui::Event::ArrowUp || event == ftxui::Event::PageUp) {
    inspector_scroll_ = std::max(0, inspector_scroll_ - step);
  } else if (event == ftxui::Event::ArrowDown || event == ftxui::Event::PageDown) {
    inspector_scroll_ += step;
  } else if (event == ftxui::Event::Home) {
    inspector_scroll_ = 0;
  } else if (event == ftxui::Event::End) {
    inspector_scroll_ = std::numeric_limits<int>::max();
  } else if (event == ftxui::Event::Escape || event == ftxui::Event::Return ||
             event == ftxui::Event::F4 ||
             (event.is_character() && event.input() == "q")) {
    overlay_ = Overlay::None;
    inspector_scroll_ = 0;
  }
  // Every other key is consumed: a key pressed behind the overlay must never
  // become a hidden grid action such as a delete confirmation.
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
  if (event == ftxui::Event::PageUp || event == ftxui::Event::PageDown) {
    // A retained result is one list already in memory, not pages fetched from
    // the database, so these keys move the viewport instead of asking the
    // service for another page.
    const int step = std::max(1, term_height_ - kChromeHeight);
    move_query_selection(event == ftxui::Event::PageDown ? step : -step, 0);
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
  // A script that ran `BEGIN` left a transaction on the SQL session's connection
  // (the SQL worker's own connection since T18). The editor view is where it
  // came from, so it is where it can be settled.
  if (sql_session_transaction_open_ &&
      (editor_ == nullptr || !editor_->in_transaction())) {
    if (event == ftxui::Event::CtrlS) {
      settle_connection_transaction(true);
      return true;
    }
    if (event == ftxui::Event::CtrlZ) {
      ask_confirm("Roll back the open SQL transaction?", ConfirmAction::RollbackOpenTransaction);
      return true;
    }
  }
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
    // Another instance may have appended statements since this one started, so the
    // overlay shows the file as it is now. The merge publishes nothing and reads the
    // disk under the lock; a file it cannot use is recovered or refused, and the
    // reason becomes the durable notice instead of an empty list with no explanation.
    history_->merge_from_disk();
    note_history_problem();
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
  // The documented pane switch. Without it the object list could never receive
  // the keyboard, so switching tables was impossible.
  if (event == ftxui::Event::F5) {
    refresh_objects();
    if (has_selection()) select_object(static_cast<std::size_t>(selected_object_));
    set_status("Refreshed");
    return true;
  }
  if (event == ftxui::Event::F9) {
    // Opening the panel is cheap metadata; the success message is empty.
    database_info_pending_status_.clear();
    load_database_info();
    return true;
  }
  if (event == ftxui::Event::F6) {
    active_panel_ = active_panel_ == Panel::Structure ? Panel::Data : Panel::Structure;
    set_status(active_panel_ == Panel::Structure
                   ? "Object list focused (F6 returns to the data pane)"
                   : "Data pane focused");
    return true;
  }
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
    scroll_columns(-visible_column_count(page_, true));
    return true;
  }
  if (event == ftxui::Event::ArrowRightCtrl) {
    scroll_columns(visible_column_count(page_, true));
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
  // Manual per-column widths of the browser grid. The selected column is the
  // one adjusted; '0' returns it to natural, '*' returns every column. Nothing
  // is persisted: a fresh session measures every column again.
  if (event.is_character() &&
      (event.input() == "-" || event.input() == "=" || event.input() == "+")) {
    adjust_selected_column_width(event.input() == "-" ? -1 : 1);
    return true;
  }
  if (event.is_character() && event.input() == "0") {
    reset_selected_column_width();
    return true;
  }
  if (event.is_character() && event.input() == "*") {
    reset_all_column_widths();
    return true;
  }
  if (event == ftxui::Event::CtrlS) {
    // With an open session the global rule already settled it; here nothing is
    // pending, so the user still gets told instead of silence.
    commit_changes();
    return true;
  }
  if (event == ftxui::Event::CtrlZ) {
    if (editor_->in_transaction()) {
      ask_confirm("Roll back all pending changes?", ConfirmAction::RollbackChanges);
    } else {
      set_status("Nothing to roll back");
    }
    return true;
  }
  if (event == ftxui::Event::CtrlF) {
    filter_buffer_.set(filter_applied_);
    overlay_ = Overlay::Filter;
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
  // The background-result wakeup (see `run()`): consumed here, before any
  // overlay, prompt or view handler, because it carries no user intent. The
  // frame that follows applies the posted results on this thread.
  if (event == ftxui::Event::Special("\x00")) {
    return true;
  }
  if (event == ftxui::Event::F10) {
    request_exit();
    return true;
  }
  // Ctrl+C, however it arrived: a live terminal in raw mode delivers the `0x03`
  // byte, and the watcher posts the same event for SIGINT or live SIGHUP.
  // While an operation is running it cancels that operation -- the running
  // SQLite statement is interrupted through the worker's progress handler, and
  // a cancelled transfer stops between records. With nothing running it is the
  // guarded quit it always was.
  if (event.input() == "\x03" && !event.is_character()) {
    if (background_busy()) {
      cancel_busy_operations();
      return true;
    }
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
  if (overlay_ == Overlay::Inspect) return handle_inspect_event(event);

  // Settling pending grid work is the one action that belongs to no view: it acts
  // on the editor session wherever the keyboard is. With nothing open it is left
  // to the view instead of silently doing nothing.
  if (editor_ != nullptr && editor_->in_transaction()) {
    if (event == ftxui::Event::CtrlS) {
      commit_changes();
      return true;
    }
    if (event == ftxui::Event::CtrlZ) {
      ask_confirm("Roll back all pending changes?", ConfirmAction::RollbackChanges);
      return true;
    }
  }

  if (event == ftxui::Event::F2) {
    view_ = view_ == View::Editor ? View::Browser : View::Editor;
    // Coming back to the browser re-reads the connection's transaction state: a
    // script may have opened one while the editor had the keys, and the status
    // line has to say so without the frame having to ask.
    sync_connection_transaction_state();
    set_status("");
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

  // Every view gets its own handler before anything reaches the browser grid:
  // keys that mean something else in another view must never become a hidden grid
  // action here.
  if (view_ == View::DatabaseInfo) return handle_database_info_event(event);
  if (view_ == View::Schema) return handle_schema_event(event);
  if (view_ == View::Editor) return handle_editor_event(event);
  return handle_browser_event(event);
}


int App::run() {
  auto screen = ftxui::ScreenInteractive::Fullscreen();

  // FTXUI ends its own loop when it sees Ctrl+C and suspends the process on
  // Ctrl+Z, even when the component catches those events. Both bytes belong to
  // this application: Ctrl+C is the guarded quit path and Ctrl+Z discards
  // pending grid work. Letting the framework act on either one would leave the
  // loop behind the question the user still has to answer, so both are handed
  // to the application. Measured in `App::run`'s pty scenarios, and the reason
  // is in `docs/ui-and-limits.md`.
  screen.ForceHandleCtrlC(false);
  screen.ForceHandleCtrlZ(false);

  // The frame is composed by `App::render_frame()`, the same function the
  // offscreen draw uses, so what a test renders is what the terminal shows.
  // Every frame starts by applying whatever background results have arrived:
  // UI state changes and published results happen here, on the main thread,
  // and nowhere else.
  auto renderer = ftxui::Renderer([this, &screen] {
    set_terminal_size(screen.dimx(), screen.dimy());
    apply_posted_results();
    return render_frame();
  });

  auto root = ftxui::CatchEvent(
      std::move(renderer), [this, &screen](const ftxui::Event& event) {
        return handle_event(event, screen);
      });

  // Install after FTXUI takes its signal dispositions and sets up terminal
  // input. Only a hangup on that terminal (not EOF on a pipe) proves loss.
  bool terminal_input = false;
  ui::SignalWatcher watcher{[this, &screen, &terminal_input](ui::Signal signal) {
    if (signal == ui::Signal::Hangup && terminal_input) {
      // Closing the master sends SIGHUP, but FTXUI need not stop its loop.
      // Check the descriptor without consuming any of the user's input.
      pollfd input{STDIN_FILENO, POLLIN, 0};
      int ready;
      do {
        ready = ::poll(&input, 1, 0);
      } while (ready < 0 && errno == EINTR);
      if (ready > 0 && (input.revents & POLLHUP) != 0) {
        screen.Post(ftxui::Closure{[this, &screen] {
          abandon_session();
          screen.Exit();
        }});
        return;
      }
    }
    // SIGHUP alone is not evidence of terminal loss. Like SIGINT it requests
    // the same guarded quit as the raw Ctrl+C byte, never an implicit answer.
    screen.PostEvent(ftxui::Event::Special("\x03"));
  }};
  screen.Post(ftxui::Closure{[&watcher, &terminal_input] {
    terminal_input = ::isatty(STDIN_FILENO) == 1;
    watcher.install();
  }});

  // A worker posting a result wakes the loop, so the result is applied on the
  // next frame without waiting for the next key. Installed before the loop and
  // read under the mailbox's own lock, exactly like `Mailbox::post()` reads it.
  {
    mailbox_->set_wake([&screen] {
      // A posted *event* is what wakes the loop and produces a frame; a posted
      // task alone does not guarantee one. The event is a dedicated no-op that
      // `dispatch_event` consumes at its very top, so it reaches no overlay,
      // prompt or view: its only job is to make the next frame run, and the
      // frame applies the mailbox before it draws.
      screen.PostEvent(ftxui::Event::Special("\x00"));
    });
  }

  // On a live terminal only maybe_exit() authorizes exit, after any pending
  // work is settled. A loop return by itself is not evidence of terminal loss.
  screen.Loop(std::move(root));

  // The loop has ended; the exit was granted through `settle_exit()`, which
  // already retired the mailbox, cancelled and joined every worker. Shutting
  // down again is a no-op, but an exit path that never reached settle (a crash
  // guard, a lost terminal) still must not leave a worker running: it is
  // cancelled, joined and its connection closed here, before `run()` returns.
  shutdown_background_workers();
  {
    // The screen is gone: nothing may post to it any more. The mailbox is
    // retired and its wake-up cleared, so neither a result nor the loop can be
    // reached from a worker thread after this point.
    mailbox_->set_wake(nullptr);
  }
  return 0;
}


}  // namespace dbexplorer::ui
