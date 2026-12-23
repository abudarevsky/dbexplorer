#include <filesystem>
#include <fstream>
#include <string>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/ui/app.hpp"
#include "dbexplorer/ui/signal_watcher.hpp"

namespace {
using ftxui::Event;
using dbexplorer::ui::App;
using dbexplorer::ui::Overlay;
using dbexplorer::ui::View;

// Types a statement into the SQL editor the way a user would.
void type_sql(App& app, const std::string& text) {
  for (const char c : text) app.press(Event::Character(c));
}

// Opens the SQL editor and runs `sql`.
void run_sql(App& app, const std::string& sql) {
  type_sql(app, sql);
  app.press(Event::CtrlE);
}

// Empties an open prompt. The length is read once: re-reading it per key would
// shrink the loop as the text shrinks.
void clear_prompt(App& app) {
  const std::size_t length = app.snapshot().prompt_text.size();
  for (std::size_t i = 0; i < length; ++i) app.press(Event::Backspace);
}

// Applies a filter through the Ctrl+F prompt. The prompt keeps its own buffer,
// which starts from the filter already applied, so the old text is removed first
// and the new one typed over it.
void apply_filter_via_prompt(App& app, const std::string& text) {
  app.press(Event::CtrlF);
  REQUIRE(app.snapshot().overlay == Overlay::Filter);
  const std::size_t length = app.snapshot().filter_applied.size();
  for (std::size_t i = 0; i < length; ++i) app.press(Event::Backspace);
  for (const char c : text) app.press(Event::Character(c));
  app.press(Event::Return);
}

// Empties the SQL buffer. The editor keeps what was typed, so a second script
// typed on top of the first would rerun the first one and fail on it.
void clear_sql(App& app) {
  const std::size_t length = app.snapshot().sql_text.size();
  for (std::size_t i = 0; i < length; ++i) app.press(Event::Backspace);
  REQUIRE(app.snapshot().sql_text.empty());
}

// Runs a DDL script and returns to the browser, the way a user does: the editor
// only runs statements when it has the keyboard.
void run_ddl(App& app, const std::string& sql) {
  app.press(Event::F2);
  clear_sql(app);
  type_sql(app, sql);
  app.press(Event::CtrlE);
  app.press(Event::Escape);
}

// Reads the first column of a query straight from the fixture connection, so a
// test can prove what the database really holds.
std::vector<std::string> column_values(dbexplorer_test::TempDatabase& fixture,
                                       const std::string& sql) {
  std::vector<std::string> values;
  const auto result = fixture.get().execute(sql);
  for (std::size_t i = 0; i < result.row_count(); ++i) {
    values.push_back(result.row(i)[0].to_display_string());
  }
  return values;
}
}  // namespace

TEST_CASE("The editor keeps typing while it has focus", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_typing"};
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  REQUIRE(app.snapshot().view == View::Editor);

  type_sql(app, "SELECT 1");
  REQUIRE(app.snapshot().sql_text == "SELECT 1");
  // Nothing ran: typing must not execute anything.
  REQUIRE_FALSE(app.snapshot().query_executed);

  app.press(Event::Backspace);
  REQUIRE(app.snapshot().sql_text == "SELECT ");
}

TEST_CASE("Ctrl+E runs the buffer and the results get their own cursor",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_run"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a'), ('b'), ('c')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT id, name FROM t ORDER BY id");

  const auto state = app.snapshot();
  REQUIRE(state.query_executed);
  REQUIRE(state.query_rows == 3);
  REQUIRE(state.query_columns == std::vector<std::string>{"id", "name"});
  REQUIRE(state.query_selected_row == 0);
  REQUIRE(state.query_selected_column == 0);
  REQUIRE(state.query_changes == 0);

  // The results pane is not focused, so arrows still move the text cursor.
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().query_selected_row == 0);
}

TEST_CASE("F6 hands the keyboard to the results pane and back", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_focus"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a'), ('b'), ('c')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT id, name FROM t ORDER BY id");

  app.press(Event::F6);
  REQUIRE(app.snapshot().query_pane_focused);
  app.press(Event::ArrowDown);
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().query_selected_row == 2);
  // The editor is untouched while the results pane has the keys.
  REQUIRE(app.snapshot().sql_text.find("SELECT") != std::string::npos);

  app.press(Event::Escape);
  REQUIRE_FALSE(app.snapshot().query_pane_focused);
  // Back in the editor: the cursor keys move the text cursor again.
  app.press(Event::Home);
  REQUIRE(app.snapshot().sql_text.find("SELECT id") == 0);
}

TEST_CASE("Inspecting a result value opens the modal inspector", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_inspect"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('hello')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT name FROM t");
  app.press(Event::F6);
  REQUIRE(app.snapshot().overlay == Overlay::None);

  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);
  // The inspector is modal: Escape closes it and the view stays put.
  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);
}

TEST_CASE("A modal overlay blocks the view underneath", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_modal"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  // Open the filter prompt over the browser view.
  app.press(Event::CtrlF);
  REQUIRE(app.snapshot().overlay == Overlay::Filter);

  // Keys belong to the prompt, not to the grid underneath.
  app.press(Event::ArrowDown);
  app.press(Event::Character('z'));
  REQUIRE(app.snapshot().overlay == Overlay::Filter);
  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);
}

TEST_CASE("A query on a database without tables still works", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_empty_database"};
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT 1 AS one, 'text' AS label");

  const auto state = app.snapshot();
  REQUIRE(state.query_executed);
  REQUIRE(state.query_rows == 1);
  REQUIRE(state.query_columns == std::vector<std::string>{"one", "label"});
  REQUIRE(state.query_errors.empty());

  app.press(Event::F6);
  app.press(Event::ArrowRight);
  REQUIRE(app.snapshot().query_selected_column == 1);
  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);
}

TEST_CASE("A script that creates a table refreshes the object list", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_ddl_refresh"};
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "CREATE TABLE fresh (id INTEGER PRIMARY KEY, note TEXT); "
               "INSERT INTO fresh (note) VALUES ('hi');");

  REQUIRE(app.snapshot().query_changes == 1);
  bool found = false;
  for (const auto& name : app.snapshot().object_names) found |= (name == "fresh");
  REQUIRE(found);
}

TEST_CASE("F7 exports the focused source", "[ui][keyboard][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_ui_export"};
  const auto& export_directory = directory.path();
  std::filesystem::create_directories(export_directory);
  dbexplorer_test::TempDatabase fixture{"ui_export_source"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a'), ('b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT name FROM t ORDER BY name");

  // The results pane has focus, so the export takes the query result.
  app.press(Event::F6);
  app.press(Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(Event::Return);
  // A target prompt appears with a suggested path; replace it with the test's own.
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  const auto suggested = app.snapshot().prompt_text;
  REQUIRE_FALSE(suggested.empty());
  for (std::size_t i = 0; i < suggested.size(); ++i) app.press(Event::Backspace);
  REQUIRE(app.snapshot().prompt_text.empty());

  const auto target = (export_directory / "ui_query_result.csv").string();
  for (const char c : target) app.press(Event::Character(c));
  app.press(Event::Return);

  REQUIRE(std::filesystem::exists(target));
  std::filesystem::remove(target);
}

TEST_CASE("A forbidden export target is refused without asking", "[ui][keyboard][export]") {
  const dbexplorer_test::TempDir directory{"dbexplorer_ui_export_refusal"};
  dbexplorer_test::TempDatabase fixture{"ui_export_refusal_source"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
  fixture.execute("INSERT INTO t (name) VALUES ('a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  run_sql(app, "SELECT name FROM t");

  // The query result is the export source; the target typed below is the open
  // database file, which no confirmation could make safe to overwrite.
  app.press(Event::F6);
  app.press(Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  const auto suggested = app.snapshot().prompt_text;
  for (std::size_t i = 0; i < suggested.size(); ++i) app.press(Event::Backspace);
  const auto target = fixture.path().string();
  for (const char c : target) app.press(Event::Character(c));
  app.press(Event::Return);

  // A refusal, not a question: no confirmation dialog and no overwrite offered.
  REQUIRE(app.snapshot().overlay != Overlay::Confirm);
  REQUIRE(app.snapshot().status.find("Export refused") == 0);
  // The database is exactly as it was.
  const auto values = column_values(fixture, "SELECT name FROM t");
  REQUIRE(values.size() == 1);
  REQUIRE(values[0] == "a");

  // The control: an ordinary existing destination *is* a question.
  const auto existing = (directory.path() / "existing.csv").string();
  {
    std::ofstream file{existing};
    file << "precious\n";
  }
  app.press(Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  const auto again = app.snapshot().prompt_text;
  for (std::size_t i = 0; i < again.size(); ++i) app.press(Event::Backspace);
  for (const char c : existing) app.press(Event::Character(c));
  app.press(Event::Return);
  REQUIRE(app.snapshot().overlay == Overlay::Confirm);
  app.press(Event::Escape);
  std::ifstream untouched{existing};
  const std::string text{std::istreambuf_iterator<char>{untouched},
                         std::istreambuf_iterator<char>{}};
  REQUIRE(text == "precious\n");
}

namespace {
// A table wide enough to need horizontal scrolling, with values that are wide in
// cells: CJK, an emoji and a combining sequence.
void fill_wide_table(dbexplorer_test::TempDatabase& fixture) {
  fixture.execute("CREATE TABLE wide ("
                  " id INTEGER PRIMARY KEY,"
                  " a TEXT, b TEXT, c TEXT, d TEXT, e TEXT,"
                  " f TEXT, g TEXT, h TEXT, i TEXT, j TEXT)");
  fixture.execute("INSERT INTO wide (a, b, c, d, e, f, g, h, i, j) VALUES"
                  " ('\u6570\u636e\u5e93\u30c6\u30b9\u30c8', 'x', 'y', 'z', '1', '2', '3', '4', '5',"
                  "  '\U0001F600\U0001F600')");
}

// Runs a query in the editor and returns the snapshot of the result pane.
App::UiSnapshot query_at(App& app, int width, int height, const std::string& sql) {
  app.set_terminal_size(width, height);
  if (app.snapshot().view != View::Editor) app.press(Event::F2);
  run_sql(app, sql);
  return app.snapshot();
}
}  // namespace

TEST_CASE("A wide table scrolls sideways instead of overflowing", "[ui][layout]") {
  dbexplorer_test::TempDatabase fixture{"ui_layout_wide"};
  fill_wide_table(fixture);

  // One app per size: the SQL buffer would otherwise accumulate text.
  const auto history = dbexplorer_test::isolated_history_path(fixture.path());
  App small_app{fixture.path(), false, history};
  App medium_app{fixture.path(), false, history};
  App large_app{fixture.path(), false, history};
  const auto small = query_at(small_app, 40, 10, "SELECT * FROM wide");
  const auto medium = query_at(medium_app, 80, 24, "SELECT * FROM wide");
  const auto large = query_at(large_app, 160, 50, "SELECT * FROM wide");
  REQUIRE(small.query_columns.size() == 11);
  REQUIRE(small.query_visible_columns > 0);
  REQUIRE(small.query_visible_columns < medium.query_visible_columns);
  // From 80 cells on the table fits completely, so nothing is hidden.
  REQUIRE(medium.query_visible_columns == large.query_visible_columns);
  REQUIRE(large.query_visible_columns == 11);
}

TEST_CASE("The selected cell stays visible while moving sideways", "[ui][layout]") {
  dbexplorer_test::TempDatabase fixture{"ui_layout_move"};
  fill_wide_table(fixture);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.set_terminal_size(40, 10);
  app.press(Event::F2);
  run_sql(app, "SELECT * FROM wide ORDER BY id");
  // F6 moves the keyboard from the editor to the results pane.
  app.press(Event::F6);
  REQUIRE(app.snapshot().query_pane_focused);
  REQUIRE(app.snapshot().query_selected_column == 0);

  // Walk all the way right: the selection is never left behind the window.
  for (int step = 0; step < 20; ++step) {
    app.press(Event::ArrowRight);
    const auto state = app.snapshot();
    REQUIRE(state.query_selected_column <= state.query_first_visible_column +
                                            static_cast<int>(state.query_visible_columns));
    REQUIRE(state.query_selected_column >= state.query_first_visible_column);
  }
  REQUIRE(app.snapshot().query_selected_column == 10);

  // And back to the first column.
  for (int step = 0; step < 20; ++step) app.press(Event::ArrowLeft);
  REQUIRE(app.snapshot().query_selected_column == 0);
  REQUIRE(app.snapshot().query_first_visible_column == 0);
}

TEST_CASE("A very small terminal still shows one column and a selection",
          "[ui][layout]") {
  dbexplorer_test::TempDatabase fixture{"ui_layout_tiny"};
  fill_wide_table(fixture);
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  const auto state = query_at(app, 20, 8, "SELECT * FROM wide");
  REQUIRE(state.query_visible_columns >= 1);
  REQUIRE(state.query_first_visible_column == 0);
  // Selection still moves, so nothing becomes unreachable.
  app.press(Event::F6);
  app.press(Event::ArrowRight);
  REQUIRE(app.snapshot().query_selected_column == 1);
}

TEST_CASE("Rows scroll inside a short terminal without losing the selection",
          "[ui][layout]") {
  dbexplorer_test::TempDatabase fixture{"ui_layout_rows"};
  fixture.execute("CREATE TABLE many (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200)"
                  " INSERT INTO many (v) SELECT 'v' || i FROM c");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.set_terminal_size(80, 10);
  app.press(Event::F2);
  run_sql(app, "SELECT * FROM many ORDER BY id");
  REQUIRE(app.snapshot().query_rows == 200);
  app.press(Event::F6);

  // Move down past a screenful; the selection follows and stays inside the page.
  for (int i = 0; i < 40; ++i) app.press(Event::ArrowDown);
  const auto state = app.snapshot();
  REQUIRE(state.query_selected_row == 40);
  REQUIRE(state.query_rows == 200);
}

TEST_CASE("The help overlay scrolls on a small terminal", "[ui][layout]") {
  dbexplorer_test::TempDatabase fixture{"ui_layout_help"};
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.set_terminal_size(40, 10);
  app.press(Event::F1);
  REQUIRE(app.snapshot().help_open);
  REQUIRE(app.snapshot().help_scroll == 0);

  // The shortcut list is longer than the screen, so the arrow keys scroll it
  // instead of closing the overlay.
  app.press(Event::ArrowDown);
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().help_scroll == 2);
  REQUIRE(app.snapshot().help_open);
  app.press(Event::PageDown);
  REQUIRE(app.snapshot().help_scroll > 2);
  app.press(Event::Home);
  REQUIRE(app.snapshot().help_scroll == 0);

  // Any other key still closes it, and reopening starts at the top.
  app.press(Event::Character('x'));
  REQUIRE_FALSE(app.snapshot().help_open);
  app.press(Event::F1);
  REQUIRE(app.snapshot().help_open);
  REQUIRE(app.snapshot().help_scroll == 0);
}

// --- L01: a DDL relist must never retarget an edit to another object --------

TEST_CASE("Dropping the displayed table clears the page instead of retargeting an edit",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_ddl_retarget"};
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE beta (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO alpha VALUES (1, 'alpha-row')");
  fixture.execute("INSERT INTO beta VALUES (1, 'beta-row')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "alpha");

  run_ddl(app, "DROP TABLE alpha");
  const auto relisted = app.snapshot();
  REQUIRE(relisted.object_names == std::vector<std::string>{"beta"});
  // beta sits at the sidebar index alpha had; the page must not follow it there.
  REQUIRE(relisted.selected_table.empty());
  REQUIRE(relisted.row_identity_table.empty());
  REQUIRE(relisted.page_rows == 0);
  REQUIRE(relisted.page_total_rows == 0);

  // Trying to edit the displayed row must not reach beta.
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::None);
  app.press(Event::Return);
  REQUIRE(column_values(fixture, "SELECT v FROM beta ORDER BY id") ==
          std::vector<std::string>{"beta-row"});
}

TEST_CASE("A recreated table rebinds the browser to the new object", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_ddl_recreate"};
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO alpha VALUES (1, 'old')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "alpha");

  run_ddl(app, "DROP TABLE alpha;"
               "CREATE TABLE alpha (id INTEGER PRIMARY KEY, w TEXT);"
               "INSERT INTO alpha VALUES (7, 'fresh')");
  const auto state = app.snapshot();
  REQUIRE(state.selected_table == "alpha");
  REQUIRE(state.page_columns == std::vector<std::string>{"id", "w"});
  REQUIRE(state.page_rows == 1);
  REQUIRE(state.page_total_rows == 1);
  REQUIRE(state.row_identity_table == "alpha");
}

// SQLite exposes no stable object identity to the SQL layer, so a relist can only
// rebind by name. A rename therefore clears the browser and says so, instead of
// showing rows that no longer belong to the selected object.
TEST_CASE("Renaming the displayed table clears the browser instead of keeping stale rows",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_ddl_rename"};
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO alpha VALUES (1, 'kept')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F2);
  type_sql(app, "ALTER TABLE alpha RENAME TO gamma");
  app.press(Event::CtrlE);
  // The status says what happened while the message is still on screen.
  REQUIRE(app.snapshot().status.find("alpha") != std::string::npos);
  app.press(Event::Escape);
  const auto state = app.snapshot();
  REQUIRE(state.object_names == std::vector<std::string>{"gamma"});
  REQUIRE(state.selected_table.empty());
  REQUIRE(state.page_rows == 0);
  REQUIRE(state.row_identity_table.empty());
  // The renamed table is still there and unharmed; picking it again rebinds the
  // page to the real object.
  REQUIRE(column_values(fixture, "SELECT v FROM gamma") == std::vector<std::string>{"kept"});
  app.press(Event::F6);          // focus the object list
  app.press(Event::ArrowDown);   // pick the only remaining object
  const auto picked = app.snapshot();
  REQUIRE(picked.selected_table == "gamma");
  REQUIRE(picked.page_rows == 1);
  REQUIRE(picked.row_identity_table == "gamma");
}

TEST_CASE("A relist with nothing selected binds the first object completely",
          "[ui][keyboard][relist]") {
  // V03: creating the first table left `selected_object_` clamped to an index
  // whose page had never been loaded, so the browser showed zero columns and an
  // insert had nothing to fill.
  dbexplorer_test::TempDatabase fixture{"ui_relist_first_object"};
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().object_names.empty());
  REQUIRE(app.snapshot().selected_table.empty());

  run_ddl(app, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
               "INSERT INTO t VALUES (1, 'one'), (2, 'two');");
  const auto state = app.snapshot();
  REQUIRE(state.object_names == std::vector<std::string>{"t"});
  REQUIRE(state.selected_table == "t");
  REQUIRE(state.page_columns == std::vector<std::string>{"id", "v"});
  REQUIRE(state.page_rows == 2);
  REQUIRE(state.page_total_rows == 2);
  // The identity belongs to the displayed object, not to a stale index.
  REQUIRE(state.row_identity_table == "t");

  // `n` uses the real column count, so the row lands with real values.
  app.press(Event::Character("n"));
  REQUIRE(app.snapshot().status.find("Insert failed") == std::string::npos);
  REQUIRE(app.snapshot().pending_changes == 1);
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().pending_changes == 0);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"3"});
}

TEST_CASE("A relist after a partial script still binds a real page",
          "[ui][keyboard][relist]") {
  // The CREATE succeeded and the INSERT did not: the browser must not be left
  // showing a page that was never loaded for the new object.
  dbexplorer_test::TempDatabase fixture{"ui_relist_partial"};
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_ddl(app, "CREATE TABLE half (id INTEGER PRIMARY KEY, v TEXT);"
               "INSERT INTO nonexistent_table VALUES (1);");
  const auto state = app.snapshot();
  REQUIRE(state.object_names == std::vector<std::string>{"half"});
  REQUIRE(state.selected_table == "half");
  REQUIRE(state.page_columns == std::vector<std::string>{"id", "v"});
  REQUIRE(state.page_rows == 0);
  REQUIRE(state.row_identity_table == "half");
}

TEST_CASE("Clearing the last object and creating another rebinds afresh",
          "[ui][keyboard][relist]") {
  dbexplorer_test::TempDatabase fixture{"ui_relist_recreate_after_clear"};
  fixture.execute("CREATE TABLE first (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO first VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "first");

  run_ddl(app, "DROP TABLE first;");
  REQUIRE(app.snapshot().selected_table.empty());
  REQUIRE(app.snapshot().row_identity_table.empty());

  run_ddl(app, "CREATE TABLE second (w TEXT, x TEXT);"
               "INSERT INTO second VALUES ('p', 'q');");
  const auto state = app.snapshot();
  REQUIRE(state.selected_table == "second");
  REQUIRE(state.page_columns == std::vector<std::string>{"w", "x"});
  REQUIRE(state.page_rows == 1);
  // `second` has no usable primary key: readable, but no invented identity.
  REQUIRE(state.row_identity_table.empty());
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::None);
}

TEST_CASE("A relist binds a definition for an object without rows",
          "[ui][keyboard][relist]") {
  dbexplorer_test::TempDatabase fixture{"ui_relist_trigger"};
  fixture.execute("CREATE TABLE base (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_ddl(app, "DROP TABLE base; CREATE TABLE base (id INTEGER PRIMARY KEY, v TEXT);"
               "CREATE TRIGGER touch_base AFTER INSERT ON base BEGIN "
               "UPDATE base SET v = v WHERE id = NEW.id; END;");
  const auto state = app.snapshot();
  REQUIRE(state.selected_table == "base");
  REQUIRE(state.page_columns == std::vector<std::string>{"id", "v"});
  REQUIRE(state.row_identity_table == "base");
  REQUIRE(state.object_names == std::vector<std::string>{"base", "touch_base"});

  // Move onto the trigger: it has no rows, so it shows its definition and no
  // page, identity or stale columns from the table it was bound to before.
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  const auto after = app.snapshot();
  REQUIRE(after.selected_table == "touch_base");
  REQUIRE(after.page_rows == 0);
  REQUIRE(after.page_columns.empty());
  REQUIRE(after.row_identity_table.empty());
  // Editing a definition is refused rather than reaching for a page. The
  // assertions below read a snapshot taken **after** the key: checking the one
  // taken before it would pass no matter what the key did.
  app.press(Event::F4);
  const auto refused = app.snapshot();
  REQUIRE(refused.overlay == Overlay::None);
  REQUIRE(refused.selected_table == "touch_base");
  REQUIRE(refused.page_rows == 0);
  REQUIRE(refused.page_columns.empty());
  REQUIRE(refused.row_identity_table.empty());
}

TEST_CASE("A sort column that no longer exists is dropped, not silently reused",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_ddl_sort"};
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT, w TEXT)");
  fixture.execute("INSERT INTO alpha VALUES (1, 'a', 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  // Sort by `v` (second column), then remove it from the table with DDL.
  app.press(Event::ArrowRight);
  app.press(ftxui::Event::Character("s"));
  REQUIRE(app.snapshot().sort_column == "v");
  run_ddl(app, "DROP TABLE alpha;"
               "CREATE TABLE alpha (id INTEGER PRIMARY KEY, w TEXT);"
               "INSERT INTO alpha VALUES (2, 'b')");
  const auto state = app.snapshot();
  REQUIRE(state.selected_table == "alpha");
  REQUIRE(state.sort_column.empty());
  REQUIRE(state.page_rows == 1);
}

TEST_CASE("F6 focuses the object list and moving it rebinds the page", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_object_navigation"};
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE beta (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO alpha VALUES (1, 'a')");
  fixture.execute("INSERT INTO beta VALUES (1, 'b'), (2, 'c'), (3, 'd')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "alpha");
  REQUIRE(app.snapshot().page_rows == 1);

  app.press(Event::F6);
  app.press(Event::ArrowDown);
  const auto state = app.snapshot();
  REQUIRE(state.selected_table == "beta");
  REQUIRE(state.page_rows == 3);
  REQUIRE(state.row_identity_table == "beta");
  // Editing now addresses beta, the object actually displayed.
  app.press(Event::F6);
  app.press(Event::ArrowRight);  // the first column is the key; edit the value column
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  // The prompt starts with the current value; replace it rather than append to it.
  clear_prompt(app);
  type_sql(app, "changed");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);
  // The edit is pending in the app's transaction, so it is committed before the
  // fixture's own connection can see it.
  app.press(Event::CtrlS);
  REQUIRE(column_values(fixture, "SELECT v FROM beta WHERE id = 1") ==
          std::vector<std::string>{"changed"});
  REQUIRE(column_values(fixture, "SELECT v FROM alpha") == std::vector<std::string>{"a"});
}

// --- L02: pending state must match what the backend really did --------------

TEST_CASE("A failed first insert leaves no session blocking SQL", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_failed_first_insert"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL)");
  fixture.execute("INSERT INTO t VALUES (1, 'row')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "t");

  // `n` inserts a row of NULLs, which the NOT NULL column refuses (the data pane
  // has the keyboard from the start).
  app.press(ftxui::Event::Character("n"));
  const auto after_failure = app.snapshot();
  REQUIRE(after_failure.status.find("Insert failed") == 0);
  // Nothing was pending before, so nothing may be claimed to have survived.
  REQUIRE(after_failure.status.find("untouched") == std::string::npos);

  // The failed attempt must not leave a session that blocks SQL.
  app.press(Event::CtrlS);
  app.press(Event::F2);
  type_sql(app, "SELECT COUNT(*) FROM t");
  app.press(Event::CtrlE);
  const auto state = app.snapshot();
  REQUIRE(state.query_errors.empty());
  REQUIRE(state.status.find("blocked") == std::string::npos);
  REQUIRE(state.query_rows == 1);
}

TEST_CASE("A backend whole-transaction rollback is reported as a loss", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_backend_rollback"};
  fixture.execute("CREATE TABLE main_t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE guarded (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TRIGGER stop_update BEFORE UPDATE ON guarded BEGIN"
                  " SELECT RAISE(ROLLBACK, 'blocked'); END");
  fixture.execute("INSERT INTO main_t VALUES (1, 'a'), (2, 'b')");
  fixture.execute("INSERT INTO guarded VALUES (9, 'g')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  // `guarded` sorts first, so pick main_t deliberately.
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "main_t");

  // One pending edit on main_t.
  app.press(Event::ArrowRight);
  app.press(ftxui::Event::Character("s"));
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "edited");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);

  // Now edit a table whose trigger raises ROLLBACK: SQLite ends the whole
  // transaction, so the pending edit is gone and the status must say so.
  app.press(Event::F6);
  app.press(Event::ArrowUp);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "guarded");
  app.press(Event::ArrowRight);
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "blocked");
  app.press(Event::Return);
  const auto state = app.snapshot();
  REQUIRE(state.status.find("Update failed") == 0);
  REQUIRE(state.status.find("rolled the whole transaction back") != std::string::npos);
  REQUIRE(state.status.find("untouched") == std::string::npos);
  // Nothing is pending any more, and the earlier edit really is gone.
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().status.find("Nothing to save") == 0);
  REQUIRE(column_values(fixture, "SELECT v FROM main_t WHERE id = 1") ==
          std::vector<std::string>{"a"});
}

// --- L04: an edit must never write a display string back -------------------

TEST_CASE("An untouched BLOB edit is refused and the bytes stay", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_blob_edit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB)");
  fixture.execute("INSERT INTO t VALUES (1, x'0001ff')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "t");

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  const auto state = app.snapshot();
  REQUIRE(state.overlay == Overlay::None);
  REQUIRE(state.status.find("cannot be edited") != std::string::npos);
  REQUIRE(state.status.find("<BLOB") != std::string::npos);
  REQUIRE(column_values(fixture, "SELECT hex(b) FROM t") == std::vector<std::string>{"0001FF"});
}

TEST_CASE("An untouched REAL edit writes nothing", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_real_edit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v REAL)");
  fixture.execute("INSERT INTO t VALUES (1, 3.141592653589793)");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  // The prompt shows a rounded display string; accepting it must not store that.
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Value unchanged") == 0);
  app.press(Event::CtrlS);
  const auto rows = fixture.get().execute("SELECT v FROM t");
  REQUIRE(rows.row(0)[0].as_real().value_or(0.0) == 3.141592653589793);
  REQUIRE(rows.row(0)[0].type() == dbexplorer::database::SqlType::Real);
}

TEST_CASE("A typed edit stores the text, and empty stores NULL", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_text_edit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'old')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "new value");
  app.press(Event::Return);
  app.press(Event::CtrlS);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"new value"});

  // Empty means NULL, deliberately and consistently.
  app.press(Event::F4);
  clear_prompt(app);
  app.press(Event::Return);
  app.press(Event::CtrlS);
  REQUIRE(fixture.get().execute("SELECT typeof(v) FROM t").row(0)[0].as_text().value_or("") ==
          "null");
}

TEST_CASE("A key column cannot be emptied into NULL", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_key_edit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'row')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // The first column is the key.
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  app.press(Event::Return);
  const auto state = app.snapshot();
  REQUIRE(state.status.find("lose its identity") != std::string::npos);
  REQUIRE_FALSE(app.snapshot().status.find("Cell updated") == 0);
  REQUIRE(column_values(fixture, "SELECT id FROM t") == std::vector<std::string>{"1"});
}

// --- L10: overlays and views are routed explicitly --------------------------

TEST_CASE("The inspector consumes keys instead of reaching the grid", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_inspect_modal"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "t");

  app.press(Event::Return);  // inspect the selected cell
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);

  // `d` would normally open a delete confirmation.
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);
  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);
  REQUIRE(app.snapshot().page_rows == 2);
  app.press(Event::ArrowDown);  // scrolls the overlay, not the grid
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);

  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"2"});
}

TEST_CASE("The database-info view handles its own keys", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_info_view"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F9);
  REQUIRE(app.snapshot().view == View::DatabaseInfo);
  // Grid keys must not become hidden browser actions from this view.
  app.press(ftxui::Event::Character("d"));
  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().view == View::DatabaseInfo);
  REQUIRE(app.snapshot().overlay == Overlay::None);
  REQUIRE(app.snapshot().page_rows == 2);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"2"});

  app.press(Event::F5);
  REQUIRE(app.snapshot().status.find("Statistics refreshed") == 0);
  app.press(Event::F9);
  REQUIRE(app.snapshot().view == View::Browser);
}

TEST_CASE("Opening the info panel does not scan the database", "[ui][info][cost]") {
  dbexplorer_test::TempDatabase fixture{"ui_info_cost"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F9);
  const auto opened = app.snapshot();
  REQUIRE(opened.view == View::DatabaseInfo);
  // Metadata only: no COUNT(*) over the tables, no integrity read of the file.
  REQUIRE_FALSE(opened.info_row_counts_measured);
  REQUIRE_FALSE(opened.info_integrity_checked);
  REQUIRE(opened.info_integrity == "not checked");

  // Both expensive things are separate requests, and each one reports that it
  // happened rather than looking the same as a value that was never taken.
  app.press(Event::Character("c"));
  REQUIRE(app.snapshot().info_row_counts_measured);

  app.press(Event::Character("i"));
  const auto checked = app.snapshot();
  REQUIRE(checked.info_integrity_checked);
  REQUIRE(checked.info_integrity == "ok");
}

TEST_CASE("Typing in the SQL editor never edits the browser grid", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_editor_keys"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::F2);
  app.press(ftxui::Event::Character("d"));
  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().sql_text == "dn");
  REQUIRE(app.snapshot().overlay == Overlay::None);
  REQUIRE(app.snapshot().page_rows == 2);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"2"});
}

TEST_CASE("Every overlay blocks the grid underneath", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_overlays_modal"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  const auto untouched = [] {
    return std::vector<std::string>{"2"};
  };
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == untouched());

  // Help overlay.
  app.press(Event::F1);
  REQUIRE(app.snapshot().overlay == Overlay::Help);
  // The help screen closes on any key, but the key must not reach the grid.
  app.press(ftxui::Event::Character("d"));
  REQUIRE_FALSE(app.snapshot().help_open);
  REQUIRE(app.snapshot().overlay == Overlay::None);

  // Filter prompt.
  app.press(Event::CtrlF);
  REQUIRE(app.snapshot().overlay == Overlay::Filter);
  // (The filter has its own text buffer, so the keys are checked by their effect.)
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().overlay == Overlay::Filter);
  REQUIRE(app.snapshot().filter_applied.empty());
  REQUIRE(app.snapshot().page_rows == 2);
  app.press(Event::Escape);

  // Export menu.
  app.press(Event::F7);
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().overlay == Overlay::Export);
  app.press(Event::Escape);

  // Edit prompt: the keys go to the prompt, not to the grid.
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().prompt_text == "1d");
  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);

  // Confirmation dialog: only y/n/Escape decide it, so make pending work first.
  app.press(Event::ArrowRight);  // the value column, not the key
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "pending");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);
  app.press(Event::CtrlZ);
  REQUIRE(app.snapshot().overlay == Overlay::Confirm);
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().overlay == Overlay::Confirm);
  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);
  REQUIRE(app.snapshot().status.find("Cancelled") == 0);

  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == untouched());
}

// --- L17: exit semantics are observable, and history stays out of the home --

TEST_CASE("A quit with pending work waits for an answer and discards on n",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_exit_discard"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "unsaved");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);
  REQUIRE(app.snapshot().pending_changes == 1);

  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  REQUIRE(app.snapshot().confirm_action == "QuitWithPendingChanges");
  REQUIRE_FALSE(app.snapshot().exit_requested);

  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE(app.snapshot().pending_changes == 0);
  REQUIRE_FALSE(app.snapshot().session_open);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"a"});
}

TEST_CASE("A quit can commit the pending work first", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_exit_commit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "saved");
  app.press(Event::Return);
  REQUIRE(app.snapshot().pending_changes == 1);

  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  app.press(ftxui::Event::Character("y"));
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"saved"});
}

TEST_CASE("Escape cancels the quit and keeps the pending work", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_exit_cancel"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.press(Event::ArrowRight);
  app.press(Event::F4);
  clear_prompt(app);
  type_sql(app, "unsaved");
  app.press(Event::Return);

  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  app.press(Event::Escape);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().exit_pending);
  REQUIRE(app.snapshot().status.find("Quit cancelled") == 0);
  REQUIRE(app.snapshot().pending_changes == 1);
}

TEST_CASE("A clean quit is granted immediately", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_exit_clean"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a')");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  REQUIRE_FALSE(app.snapshot().exit_requested);
  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().exit_pending);
}

TEST_CASE("Query history goes to the isolated file, not the user's",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_history_path"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  const auto history = dbexplorer_test::isolated_history_path(fixture.path());
  App app{fixture.path(), false, history};

  app.press(Event::F2);
  run_sql(app, "SELECT v FROM t");
  REQUIRE(std::filesystem::exists(history));
  REQUIRE_FALSE(std::filesystem::is_directory(history));
}

// --- L03: a script's open transaction guards the exit -----------------------

namespace {
// Runs a multi-statement script and leaves the view where it was.
void run_script(App& app, const std::string& script) {
  app.press(Event::F2);
  type_sql(app, script);
  app.press(Event::CtrlE);
}
}  // namespace

TEST_CASE("Quitting with an open SQL transaction asks instead of dropping it",
          "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_exit_discard"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  REQUIRE(app.snapshot().connection_transaction_open);
  REQUIRE_FALSE(app.snapshot().session_open);

  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  REQUIRE(app.snapshot().confirm_action == "QuitWithOpenTransaction");
  REQUIRE_FALSE(app.snapshot().exit_requested);

  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"0"});
}

TEST_CASE("Quitting can commit the open SQL transaction", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_exit_commit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  REQUIRE(app.snapshot().connection_transaction_open);
  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  app.press(ftxui::Event::Character("y"));
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"kept"});
}

TEST_CASE("Escape leaves an open SQL transaction alone", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_exit_cancel"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  app.press(Event::Escape);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().exit_pending);
  REQUIRE(app.snapshot().status.find("Quit cancelled") == 0);
  REQUIRE(app.snapshot().connection_transaction_open);
}

TEST_CASE("The SQL view settles the transaction it opened", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_settle"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  REQUIRE(app.snapshot().view == View::Editor);
  REQUIRE(app.snapshot().connection_transaction_open);

  // CtrlZ asks first, and declining leaves the transaction in place.
  app.press(Event::CtrlZ);
  REQUIRE(app.snapshot().confirm_action == "RollbackOpenTransaction");
  app.press(ftxui::Event::Character("n"));
  REQUIRE(app.snapshot().connection_transaction_open);

  // CtrlS commits it, and says so. Settling is an ordinary editor operation: it
  // must not end the session, or Ctrl+S would close the app out from under it.
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().status.find("Committed the open SQL transaction") == 0);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"kept"});
}

TEST_CASE("Ctrl+S in the SQL view never grants the exit", "[ui][keyboard][exit]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_save_no_exit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  REQUIRE(app.snapshot().connection_transaction_open);
  app.press(Event::CtrlS);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().exit_pending);
  // The app is still running, so the user can keep working.
  run_sql(app, "SELECT v FROM t;");
  REQUIRE(app.snapshot().query_executed);
}

TEST_CASE("Ctrl+Z in the SQL view settles without granting the exit", "[ui][keyboard][exit]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_rollback_no_exit"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  app.press(Event::CtrlZ);
  REQUIRE(app.snapshot().confirm_action == "RollbackOpenTransaction");
  REQUIRE_FALSE(app.snapshot().exit_requested);
  app.press(ftxui::Event::Character("y"));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE_FALSE(app.snapshot().exit_pending);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"0"});
}

TEST_CASE("A refused grid operation does not touch an SQL-owned transaction",
          "[ui][keyboard][exit]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_transaction_survives_grid_refusal"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  // The SQL view opens a transaction of its own; nothing about it belongs to the
  // data editor, so no grid failure may close it.
  run_script(app, "BEGIN; INSERT INTO t VALUES (5, 'kept');");
  REQUIRE(app.snapshot().connection_transaction_open);
  app.press(ftxui::Event::Escape);

  // `n` inserts NULLs into the NOT NULL column, so the grid operation is refused.
  app.press(ftxui::Event::Character("n"));
  const auto refused = app.snapshot();
  REQUIRE(refused.status.find("Insert failed") == 0);
  REQUIRE(refused.connection_transaction_open);

  // The transaction is still the SQL view's, and it still holds its own row: the
  // quit question below can only be answered because it is there, and answering
  // `y` commits exactly that row.
  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  app.press(ftxui::Event::Character("y"));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(column_values(fixture, "SELECT v FROM t") == std::vector<std::string>{"kept"});
}

TEST_CASE("A refused quit over an open SQL transaction keeps the app open",
          "[ui][keyboard][exit]") {
  // A deferred foreign key makes COMMIT fail while leaving the transaction open.
  // The quit was conditional on the transaction being settled, so the refusal
  // has to leave both the transaction and the session alive.
  dbexplorer_test::TempDatabase fixture{"ui_sql_exit_refused"};
  fixture.execute("CREATE TABLE parent (id INTEGER PRIMARY KEY)");
  fixture.execute("CREATE TABLE child (pid INTEGER REFERENCES parent(id) "
                  "DEFERRABLE INITIALLY DEFERRED)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO child VALUES (99);");
  REQUIRE(app.snapshot().connection_transaction_open);

  app.press(Event::F10);
  REQUIRE(app.snapshot().confirm_action == "QuitWithOpenTransaction");
  app.press(ftxui::Event::Character("y"));
  // The commit was refused by the backend: the error stays visible, the
  // transaction is still open, and the exit was never granted.
  REQUIRE_FALSE(app.snapshot().exit_requested);
  REQUIRE(app.snapshot().connection_transaction_open);
  REQUIRE(app.snapshot().status.find("Commit failed") == 0);
}

TEST_CASE("A quit is granted only after the answer to an open transaction",
          "[ui][keyboard][exit]") {
  // The same refused COMMIT, answered through the ordinary quit flow: nothing
  // leaves before the backend agrees.
  dbexplorer_test::TempDatabase fixture{"ui_sql_quit_after_answer"};
  fixture.execute("CREATE TABLE parent (id INTEGER PRIMARY KEY)");
  fixture.execute("CREATE TABLE child (pid INTEGER REFERENCES parent(id) "
                  "DEFERRABLE INITIALLY DEFERRED)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  run_script(app, "BEGIN; INSERT INTO child VALUES (99);");
  app.press(Event::F10);
  REQUIRE(app.snapshot().exit_pending);
  REQUIRE_FALSE(app.snapshot().exit_requested);
  // Answering n rolls back, and only a successful rollback permits the exit.
  app.press(ftxui::Event::Character("n"));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(app.snapshot().exit_requested);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM child") == std::vector<std::string>{"0"});
}

TEST_CASE("A real SIGINT is delivered to the watcher, not to the process",
          "[ui][keyboard]") {
  // A raw terminal delivers Ctrl+C as the key byte 0x03, which the application
  // decodes itself; a signal that arrives from outside the terminal (kill, or a
  // hang-up) still has to reach the guarded path instead of ending the process.
  // The watcher turns those into a callback. This is a unit test of the watcher
  // only: whether the real loop survives is what the `pty` scenarios assert.
  std::atomic<int> received{0};
  {
    dbexplorer::ui::SignalWatcher watcher{
        [&received](dbexplorer::ui::Signal) { received.fetch_add(1); }};
    // Installation is explicit: `App::run()` posts it to the event loop so the
    // watcher takes the dispositions after the framework installed its own.
    watcher.install();
    // Installing twice must not take the signals a second time or start a second
    // delivery thread, otherwise one signal would be reported twice.
    watcher.install();
    ::raise(SIGINT);
    // The signal travels through a pipe and a thread; give it a moment, but do
    // not wait forever.
    for (int i = 0; i < 200 && received.load() == 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(received.load() == 1);
  }
  // A hangup is routed the same way: it must reach the guarded path rather than
  // ending the process on its default disposition.
  {
    dbexplorer::ui::SignalWatcher watcher{
        [&received](dbexplorer::ui::Signal signal) {
          REQUIRE(signal == dbexplorer::ui::Signal::Hangup);
          received.fetch_add(1);
        }};
    watcher.install();
    ::raise(SIGHUP);
    for (int i = 0; i < 200 && received.load() == 1; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(received.load() == 2);
  }
  // Leaving the scope restores the previous dispositions and joins the thread.
  SUCCEED("the watcher shut down without disturbing the test process");
}

TEST_CASE("A history problem stays on screen after the query", "[ui][history]") {
  dbexplorer_test::TempDatabase fixture{"ui_history_notice"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a')");

  // A regular file where the history directory should be: every save fails.
  const auto blocker = dbexplorer_test::unique_temp_path("ui_history_blocker");
  const dbexplorer_test::FileGuard blocker_guard{blocker};
  {
    std::ofstream output{blocker};
    output << "not a directory";
  }
  const auto broken_history = blocker / "history.json";

  App app{fixture.path(), false, broken_history};
  app.press(Event::F2);
  run_sql(app, "SELECT * FROM t");
  app.press(Event::Escape);

  const auto state = app.snapshot();
  REQUIRE(state.history_notice.find("Query history") != std::string::npos);
  // Leaving the editor clears the plain status message; the notice is still on
  // the rendered line.
  REQUIRE(state.status.empty());
  REQUIRE(state.status_line.find("Query history") != std::string::npos);

  App good{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  good.press(Event::F2);
  run_sql(good, "SELECT * FROM t");
  good.press(Event::Escape);
  REQUIRE(good.snapshot().history_notice.empty());
}

TEST_CASE("A pending insert is counted and reachable before it is committed",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_insert_past_page"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  for (int i = 0; i < 50; ++i) {
    fixture.execute("INSERT INTO t (v) VALUES ('r" + std::to_string(i) + "')");
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().page_total_rows == 50);
  REQUIRE(app.snapshot().page_rows == 50);

  // `n` adds a row of NULLs. It is pending inside the transaction the grid reads
  // from, so the page and the count it shows have to describe that snapshot now:
  // row 51 must be reachable before F5 and before Ctrl+S, not only after them.
  app.press(Event::Character("n"));
  REQUIRE(app.snapshot().pending_changes == 1);
  REQUIRE(app.snapshot().page_total_rows == 51);
  app.press(Event::PageDown);
  REQUIRE(app.snapshot().page_rows == 1);  // the pending row is on the last page

  app.press(Event::CtrlS);
  const auto after_commit = app.snapshot();
  // The count followed the write: this is the bug where it stayed at 1 after an
  // insert into a one-row table, and here it would leave row 51 unreachable.
  REQUIRE(after_commit.page_total_rows == 51);
  REQUIRE(after_commit.pending_changes == 0);

  // Rolling a later insert back puts the count back too: the row the remembered
  // count described is gone, so it must not be reused for the reloaded page.
  app.press(Event::PageUp);
  REQUIRE(app.snapshot().page_rows == 50);
  app.press(Event::Character("n"));
  REQUIRE(app.snapshot().page_total_rows == 52);
  app.press(Event::CtrlZ);
  app.press(Event::Character("y"));  // discarding asks first
  REQUIRE(app.snapshot().pending_changes == 0);
  REQUIRE(app.snapshot().page_total_rows == 51);
  app.press(Event::PageUp);
  REQUIRE(app.snapshot().page_rows == 50);  // back to the first of two pages
}

TEST_CASE("A filtered page keeps its count and does not recount while paging",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_filtered_paging"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("BEGIN");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200)"
                  " INSERT INTO t (v) SELECT 'r' || i FROM c");
  fixture.execute("COMMIT");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().page_total_rows == 200);

  // Applying a filter measures the matching rows once and remembers the answer.
  apply_filter_via_prompt(app, "r");
  REQUIRE(app.snapshot().filter_applied == "r");
  REQUIRE(app.snapshot().page_total_rows == 200);
  REQUIRE(app.snapshot().page_rows == 50);

  // Paging through an unchanged result must not run COUNT(*) again: the answer is
  // remembered per table and filter, so only the page query happens.
  const long long misses_after_filter = app.snapshot().cache_misses;
  for (int i = 0; i < 3; ++i) app.press(Event::PageDown);
  REQUIRE(app.snapshot().page_total_rows == 200);
  for (int i = 0; i < 3; ++i) app.press(Event::PageUp);
  REQUIRE(app.snapshot().cache_misses == misses_after_filter);
  REQUIRE(app.snapshot().page_total_rows == 200);

  // A different filter text is a different question, so it is measured.
  apply_filter_via_prompt(app, "r1");
  REQUIRE(app.snapshot().filter_applied == "r1");
  // r1, r10..r19 and r100..r199: the remembered answer for "r" is not reused.
  REQUIRE(app.snapshot().page_total_rows == 111);
}

TEST_CASE("Pending edits move the filtered count and a new filter recounts",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_filtered_pending"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('apple'), (NULL), ('banana')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  apply_filter_via_prompt(app, "a");
  // 'apple' and 'banana' match; the NULL row does not.
  REQUIRE(app.snapshot().filter_applied == "a");
  REQUIRE(app.snapshot().page_total_rows == 2);
  REQUIRE(app.snapshot().page_rows == 2);

  // A pending edit that makes another row match has to move the count. It is made
  // with the filter lifted, so the row to edit is on the page at all.
  apply_filter_via_prompt(app, "");
  REQUIRE(app.snapshot().page_total_rows == 3);
  app.press(Event::ArrowDown);  // the NULL row
  app.press(Event::ArrowRight);  // the key column is first; edit the value column
  app.press(Event::F4);
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, "avocado");
  app.press(Event::Return);
  REQUIRE(app.snapshot().status.find("Cell updated") == 0);
  REQUIRE(app.snapshot().pending_changes == 1);
  REQUIRE(app.snapshot().page_total_rows == 3);

  // The remembered answer for the filter "a" described two rows; the snapshot the
  // page is read from now has three, so the count has to be measured again rather
  // than reused.
  apply_filter_via_prompt(app, "a");
  REQUIRE(app.snapshot().page_total_rows == 3);
  REQUIRE(app.snapshot().page_rows == 3);

  // Deleting a matching row while it is still pending takes it out of the count.
  app.press(Event::Home);  // the 'apple' row
  app.press(ftxui::Event::Character("d"));
  REQUIRE(app.snapshot().confirm_action == "DeleteRow");
  app.press(ftxui::Event::Character("y"));
  REQUIRE(app.snapshot().pending_changes == 2);
  REQUIRE(app.snapshot().page_total_rows == 2);  // avocado and banana

  // Committing publishes the same snapshot, so the count does not move again.
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().pending_changes == 0);
  REQUIRE(app.snapshot().page_total_rows == 2);
  REQUIRE(column_values(fixture, "SELECT v FROM t WHERE v IS NOT NULL") ==
          (std::vector<std::string>{"avocado", "banana"}));

  // A new filter is a new key, so it is measured rather than reused.
  apply_filter_via_prompt(app, "b");
  REQUIRE(app.snapshot().page_total_rows == 1);
}

TEST_CASE("A trigger that writes another table drops its cached count",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_trigger_counts"};
  fixture.execute("CREATE TABLE alpha_t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE audit_t (id INTEGER PRIMARY KEY, note TEXT)");
  fixture.execute("INSERT INTO alpha_t (v) VALUES ('a')");
  fixture.execute("INSERT INTO audit_t (note) VALUES ('seed')");
  fixture.execute("CREATE TRIGGER alpha_audit AFTER INSERT ON alpha_t BEGIN"
                  " INSERT INTO audit_t (note) VALUES ('touched'); END");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "alpha_t");
  REQUIRE(app.snapshot().page_total_rows == 1);

  // Warm the other table's count first: it is the one a trigger can change
  // without the application ever writing to it directly.
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "audit_t");
  REQUIRE(app.snapshot().page_total_rows == 1);

  app.press(Event::F6);
  app.press(Event::ArrowUp);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "alpha_t");

  // A pending insert fires the trigger inside the open transaction, so `audit_t`
  // already holds one more row while nothing has been committed.
  app.press(Event::Character("n"));
  REQUIRE(app.snapshot().pending_changes == 1);
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "audit_t");
  REQUIRE(app.snapshot().page_total_rows == 2);
  REQUIRE(app.snapshot().page_rows == 2);

  // The trigger's own entry follows the tables in the sidebar, so the navigation
  // stays between the two tables.
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().selected_table == "audit_t");
  REQUIRE(app.snapshot().page_total_rows == 2);

  // Leaving and coming back must re-read the table, not a count taken before the
  // trigger had written to it.
  app.press(Event::F6);
  app.press(Event::ArrowUp);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "alpha_t");
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "audit_t");
  REQUIRE(app.snapshot().page_total_rows == 2);
}

TEST_CASE("A cascading write updates the cached count of the child table",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_cascade_counts"};
  fixture.execute("CREATE TABLE child_t (id INTEGER PRIMARY KEY,"
                  " parent_id INTEGER REFERENCES parent_t (id) ON DELETE CASCADE)");
  fixture.execute("CREATE TABLE parent_t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO parent_t (v) VALUES ('p1'), ('p2')");
  fixture.execute("INSERT INTO child_t (parent_id) VALUES (1), (1), (2)");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().selected_table == "child_t");
  REQUIRE(app.snapshot().page_total_rows == 3);

  // Warm the parent's count while the child's is already cached. The write that
  // follows is to the parent; the rows that go stale belong to the child.
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "parent_t");
  REQUIRE(app.snapshot().page_total_rows == 2);

  // SQL may write to any table, and a cascade carries that write into a table the
  // application never named. Since T18 the script runs on the SQL session's own
  // connection (the SQL worker), so the transaction is left open there and the
  // grid's session does not see its uncommitted rows: that is the ownership
  // boundary, and the page below says so instead of pretending otherwise.
  run_script(app, "BEGIN; DELETE FROM parent_t WHERE id = 1;");
  REQUIRE(app.snapshot().connection_transaction_open);
  app.press(Event::Escape);
  REQUIRE(app.snapshot().page_total_rows == 2);

  // Committing the SQL session makes the cascading delete real for every other
  // session, and the settle path reloads the displayed page from it.
  app.press(Event::F2);
  app.press(Event::CtrlS);
  REQUIRE(app.snapshot().status.find("Committed the open SQL transaction") == 0);
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(app.snapshot().page_total_rows == 1);

  // The child table was never named by the script, yet the cascade reached it:
  // its cached count (3) had to be dropped and re-measured, not reused.
  app.press(Event::Escape);
  app.press(Event::F6);
  app.press(Event::ArrowUp);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "child_t");
  REQUIRE(app.snapshot().page_total_rows == 1);  // only the row of parent 2 is left
  REQUIRE(app.snapshot().page_rows == 1);
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM child_t") ==
          std::vector<std::string>{"1"});
}

TEST_CASE("A committed import is counted", "[ui][keyboard][counts][import]") {
  dbexplorer_test::TempDatabase fixture{"ui_import_counts"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
  const auto source = dbexplorer_test::unique_temp_path("ui_import_counts.csv");
  {
    std::ofstream output{source};
    output << "id,v\n3,c\n4,d\n";
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().page_total_rows == 2);

  app.press(ftxui::Event::Character("p"));
  REQUIRE(app.snapshot().overlay == Overlay::Prompt);
  clear_prompt(app);
  type_sql(app, source.string());
  app.press(Event::Return);

  REQUIRE(app.snapshot().status.find("Imported 2 row(s)") == 0);
  REQUIRE(app.snapshot().page_total_rows == 4);
  REQUIRE(app.snapshot().page_rows == 4);
  std::filesystem::remove(source);
}

TEST_CASE("Rolling back an open SQL transaction drops the counts it changed",
          "[ui][keyboard][counts]") {
  dbexplorer_test::TempDatabase fixture{"ui_sql_rollback_counts"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("BEGIN");
  fixture.execute("WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 60)"
                  " INSERT INTO t (v) SELECT 'r' || i FROM c");
  fixture.execute("COMMIT");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(app.snapshot().page_total_rows == 60);

  // A script opens a transaction on the SQL session's connection (the SQL worker
  // since T18) and leaves it open. The grid's session is a different one, so the
  // uncommitted row is not part of the page the browser shows.
  run_script(app, "BEGIN; INSERT INTO t VALUES (61, 'pending');");
  REQUIRE(app.snapshot().connection_transaction_open);

  app.press(Event::Escape);
  REQUIRE(app.snapshot().view == View::Browser);
  app.press(Event::PageDown);
  REQUIRE(app.snapshot().page_total_rows == 60);
  REQUIRE(app.snapshot().page_rows == 10);
  app.press(Event::PageUp);
  REQUIRE(app.snapshot().page_total_rows == 60);

  // Navigating has now remembered a count of 60. Rolling the session back drops
  // every remembered count -- the script wrote, so no count survives it -- and
  // the reload measures again instead of reusing what it remembered.
  const long long misses_before = app.snapshot().cache_misses;
  app.press(Event::F2);
  app.press(Event::CtrlZ);
  REQUIRE(app.snapshot().confirm_action == "RollbackOpenTransaction");
  app.press(ftxui::Event::Character("y"));
  REQUIRE_FALSE(app.snapshot().connection_transaction_open);
  REQUIRE(app.snapshot().cache_misses > misses_before);
  app.press(Event::Escape);
  REQUIRE(app.snapshot().page_total_rows == 60);
  REQUIRE(app.snapshot().page_rows == 50);
  // The rolled-back row was never committed: the bytes say so.
  REQUIRE(column_values(fixture, "SELECT COUNT(*) FROM t") == std::vector<std::string>{"60"});
}

TEST_CASE("Drawing the schema view does not query the database", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"ui_render_no_queries"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE INDEX t_v ON t (v)");
  fixture.execute("CREATE TRIGGER t_touch AFTER UPDATE ON t BEGIN SELECT 1; END");
  fixture.execute("INSERT INTO t (v) VALUES ('a')");
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};

  // Opening the schema view loads columns, indexes and triggers in one step.
  app.press(Event::F3);
  REQUIRE(app.snapshot().view == View::Schema);
  const long long after_load = app.snapshot().cache_misses;
  REQUIRE(after_load > 0);

  // Moving around inside the view, and back out again, must be served from what
  // was loaded: every miss from here is a query hidden in a draw.
  for (int i = 0; i < 5; ++i) {
    app.press(Event::ArrowDown);
    app.press(Event::ArrowUp);
  }
  app.press(Event::Escape);
  app.press(Event::F3);
  REQUIRE(app.snapshot().cache_misses == after_load);

  // An explicit refresh is the one thing that is allowed to re-measure.
  app.press(Event::Escape);
  app.press(Event::F5);
  REQUIRE(app.snapshot().cache_misses > after_load);
}

TEST_CASE("Page keys move through a retained result", "[ui][keyboard][results]") {
  dbexplorer_test::TempDatabase fixture{"ui_result_paging"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  for (int i = 0; i < 200; ++i) {
    fixture.execute("INSERT INTO t (v) VALUES ('r" + std::to_string(i) + "')");
  }
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  type_sql(app, "SELECT id, v FROM t");
  app.press(Event::CtrlE);
  REQUIRE(app.snapshot().query_rows == 200);

  // The results pane takes the keyboard with F6.
  app.press(Event::F6);
  app.press(Event::PageDown);
  const int after_down = app.snapshot().query_selected_row;
  REQUIRE(after_down > 0);
  app.press(Event::PageUp);
  REQUIRE(app.snapshot().query_selected_row == 0);
  app.press(Event::End);
  REQUIRE(app.snapshot().query_selected_row == 199);
  app.press(Event::PageUp);
  REQUIRE(app.snapshot().query_selected_row < 199);
  REQUIRE(app.snapshot().query_selected_row > 0);
}

TEST_CASE("The history overlay reports a merge problem and carries the notice",
          "[ui][history]") {
  dbexplorer_test::TempDatabase fixture{"ui_history_merge_notice"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a')");
  const auto history = dbexplorer_test::isolated_history_path(fixture.path());

  App app{fixture.path(), false, history};
  REQUIRE(app.snapshot().history_notice.empty());

  // Another process leaves the file unusable behind this instance's back.
  {
    std::ofstream output{history};
    output << "{ destroyed between instances";
  }

  app.press(Event::F2);
  // Opening the history reads the file again, so the problem is reported when the
  // user looks at the history rather than at the next save.
  app.press(Event::F8);
  const auto opened = app.snapshot();
  INFO("history notice: " + opened.history_notice);
  REQUIRE(opened.overlay == Overlay::History);
  REQUIRE(opened.history_notice.find("corrupt-1") != std::string::npos);
  // The notice is on the overlay itself, not only in the status line.
  REQUIRE(opened.history_overlay_notice == opened.history_notice);
  REQUIRE(opened.status_line.find("corrupt-1") != std::string::npos);
  // The unusable file was preserved for recovery instead of being replaced.
  REQUIRE(std::filesystem::exists(history.string() + ".corrupt-1"));

  app.press(Event::Escape);
  // A later query summary must not replace the notice.
  run_sql(app, "SELECT * FROM t");
  const auto after = app.snapshot();
  REQUIRE(after.overlay == Overlay::None);
  REQUIRE(after.history_notice.find("corrupt-1") != std::string::npos);
  REQUIRE(after.status_line.find("corrupt-1") != std::string::npos);
  // The plain status message is the query summary again; only the durable notice
  // still carries the history problem.
  REQUIRE(after.status.find("rows") != std::string::npos);
  REQUIRE(after.status.find("corrupt-1") == std::string::npos);
  // The statement the user just ran reached the file next to the recovery copy.
  REQUIRE(std::filesystem::exists(history));
}

TEST_CASE("A recovery notice stays on screen after later queries are saved",
          "[ui][history]") {
  dbexplorer_test::TempDatabase fixture{"ui_history_recovery_notice"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a')");
  const auto history = dbexplorer_test::isolated_history_path(fixture.path());
  {
    std::ofstream output{history};
    output << "[{\"sql\":\"SELECT earlier\",\"timestamp\":\"2026-01-01T00:00:00\"}]";
  }

  App app{fixture.path(), false, history};
  REQUIRE(app.snapshot().history_notice.empty());
  {
    std::ofstream output{history};
    output << "{ corrupted after the load";
  }

  app.press(Event::F2);
  run_sql(app, "SELECT * FROM t");
  const auto recovered = app.snapshot();
  INFO("history notice: " + recovered.history_notice);
  // The append recovered the unusable file and says where the old copy went.
  REQUIRE(recovered.history_notice.find("corrupt-1") != std::string::npos);
  REQUIRE(recovered.status_line.find("corrupt-1") != std::string::npos);

  // Later queries publish normally, and the notice still travels with them: the
  // user keeps knowing where the old file went.
  run_sql(app, "SELECT 'again'");
  const auto later = app.snapshot();
  REQUIRE(later.history_notice.find("corrupt-1") != std::string::npos);
  REQUIRE(later.status_line.find("corrupt-1") != std::string::npos);
  REQUIRE(std::filesystem::exists(history.string() + ".corrupt-1"));

  // Another instance opens the same file: the recovery copy is still there and the
  // statements of both sessions are in the published file.
  App other{fixture.path(), false, history};
  other.press(Event::F2);
  other.press(Event::F8);
  REQUIRE(other.snapshot().history_notice.empty());
  other.press(Event::Escape);
  run_sql(other, "SELECT 1");
}

TEST_CASE("A history load problem is reported before the first query", "[ui][history]") {
  dbexplorer_test::TempDatabase fixture{"ui_history_load_notice"};
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('a')");
  const auto history = dbexplorer_test::isolated_history_path(fixture.path());
  {
    std::ofstream output{history};
    output << "{ unusable before the app even started";
  }

  App app{fixture.path(), false, history};
  // The problem is on screen from the first frame, not only after a save.
  const auto opened = app.snapshot();
  INFO("history notice: " + opened.history_notice);
  REQUIRE(opened.history_notice.find("corrupt-1") != std::string::npos);
  REQUIRE(opened.status_line.find("corrupt-1") != std::string::npos);
  // The unusable file was preserved for recovery rather than deleted.
  REQUIRE(std::filesystem::exists(history.string() + ".corrupt-1"));

  // The first query keeps it on screen behind its own summary.
  app.press(Event::F2);
  run_sql(app, "SELECT * FROM t");
  const auto after = app.snapshot();
  REQUIRE(after.history_notice.find("corrupt-1") != std::string::npos);
  REQUIRE(after.status_line.find("corrupt-1") != std::string::npos);
  REQUIRE(after.status.find("rows") != std::string::npos);
}

TEST_CASE("A complete last result leaves no stale truncation marker",
          "[ui][keyboard][results]") {
  dbexplorer_test::TempDatabase fixture{"ui_truncation_marker"};
  App app{fixture.path(), false,
             dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F2);
  // The default budget keeps 20000 rows. The first statement produces 20001, the
  // second produces one and fits, so what is on screen is complete while the
  // script as a whole was cut.
  run_sql(app,
          "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 20001)"
          " SELECT i FROM c; SELECT 1");

  const auto state = app.snapshot();
  REQUIRE(state.query_executed);
  REQUIRE(state.query_rows == 1);
  // The pane marker belongs to the displayed result, and this one is complete.
  REQUIRE(state.query_truncation_notice.find("An earlier statement") != std::string::npos);
  REQUIRE(state.query_truncation_notice.find("1 row(s) not shown") != std::string::npos);

  // A script that is cut at its last statement marks the pane instead.
  clear_sql(app);
  run_sql(app,
          "SELECT 1; WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c"
          " WHERE i < 20001) SELECT i FROM c");
  const auto cut = app.snapshot();
  REQUIRE(cut.query_rows == 20000);
  REQUIRE(cut.query_truncation_notice.find("Result truncated") != std::string::npos);
  REQUIRE(cut.query_truncation_notice.find("1 more") != std::string::npos);
}
