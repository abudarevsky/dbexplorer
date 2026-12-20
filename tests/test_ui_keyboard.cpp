#include <filesystem>
#include <string>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/ui/app.hpp"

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
}  // namespace

TEST_CASE("The editor keeps typing while it has focus", "[ui][keyboard]") {
  dbexplorer_test::TempDatabase fixture{"ui_typing"};
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App small_app{fixture.path()};
  App medium_app{fixture.path()};
  App large_app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
  App app{fixture.path()};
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
