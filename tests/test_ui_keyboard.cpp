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
  const auto directory = std::filesystem::temp_directory_path() / "dbexplorer_ui_export";
  std::filesystem::create_directories(directory);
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

  const auto target = (directory / "ui_query_result.csv").string();
  for (const char c : target) app.press(Event::Character(c));
  app.press(Event::Return);

  REQUIRE(std::filesystem::exists(target));
  std::filesystem::remove(target);
}
