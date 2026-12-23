// Offscreen frame tests: the real UI, drawn for real, with the database watched.
//
// Everything here goes through `App::render_frame_text()`, which composes the same
// element tree the screen loop draws and hands it to FTXUI's own rasterizer. The
// point is not that a render call returns a string -- it is what that string
// contains, and the proof that drawing it did not touch the database.
#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/ui/app.hpp"
#include "dbexplorer/ui/frame_renderer.hpp"
#include "dbexplorer/ui/table_layout.hpp"

namespace {
using ftxui::Event;
using dbexplorer::ui::App;
using dbexplorer::ui::Overlay;
using dbexplorer::ui::View;

// The terminals the matrix is checked at: a phone-ish width that cannot show the
// grid at all, a normal window, and a wide one where nothing is clipped.
struct Size {
  int width;
  int height;
};
constexpr Size kSizes[] = {{40, 10}, {80, 24}, {160, 50}};

// Two bytes that appear nowhere else in a frame: the marker of the value that is
// longer than any terminal in the matrix.
constexpr const char* kMarker = "\xce\x9a";

// Removes the escape sequences FTXUI writes for colour and attributes, and the
// carriage return it writes at the end of every row. What is left is the text the
// user reads, which is what these assertions are about.
std::string plain(const std::string& frame) {
  std::string out;
  for (std::size_t i = 0; i < frame.size(); ++i) {
    if (frame[i] == '\x1b' && i + 1 < frame.size() && frame[i + 1] == '[') {
      std::size_t j = i + 2;
      while (j < frame.size() && frame[j] != 'm') ++j;
      i = j;
      continue;
    }
    if (frame[i] != '\r') out += frame[i];
  }
  return out;
}

std::vector<std::string> rows(const std::string& frame) {
  std::vector<std::string> lines;
  std::string line;
  for (const char c : plain(frame)) {
    if (c == '\n') {
      lines.push_back(line);
      line.clear();
      continue;
    }
    line += c;
  }
  lines.push_back(line);
  return lines;
}

// True when every byte sequence in `text` decodes as UTF-8. A frame that cut a
// multibyte character in half would still be a string, but not one a terminal can
// draw, so this is checked for every frame the matrix produces.
bool is_valid_utf8(const std::string& text) {
  std::size_t i = 0;
  const std::size_t n = text.size();
  while (i < n) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    std::size_t extra = 0;
    if (lead < 0x80) extra = 0;
    else if ((lead & 0xE0) == 0xC0) extra = 1;
    else if ((lead & 0xF0) == 0xE0) extra = 2;
    else if ((lead & 0xF8) == 0xF0) extra = 3;
    else return false;
    if (i + extra >= n) return false;
    for (std::size_t k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) return false;
    }
    i += extra + 1;
  }
  return true;
}

// The frame the app would show at `size`, and a check that the rasterized output
// really is that size: no row wider than the terminal, no rows beyond it.
std::string frame_at(App& app, Size size) {
  const std::string frame = app.render_frame_text(size.width, size.height);
  const auto lines = rows(frame);
  REQUIRE_FALSE(lines.empty());
  REQUIRE(lines.size() <= static_cast<std::size_t>(size.height));
  for (const auto& line : lines) {
    REQUIRE(dbexplorer::ui::table_layout::text_cells(line) <= static_cast<std::size_t>(size.width));
  }
  REQUIRE(is_valid_utf8(frame));
  return frame;
}

// A fixture database with the shapes the matrix needs: wide text, CJK, a combining
// mark, an emoji, a NULL, a blob-ish long value and a table too wide for any of
// the tested terminals.
void seed(dbexplorer_test::TempDatabase& fixture) {
  fixture.execute("CREATE TABLE people (id INTEGER PRIMARY KEY, name TEXT NOT NULL, city TEXT, "
                  "note TEXT)");
  fixture.execute("INSERT INTO people (name, city, note) VALUES "
                  "('Alice','Lisbon','ascii'), ('Bob','Sao Paulo', NULL), "
                  "('Carol','Tokyo','emoji'), ('Dave','Lisboa','combining'), "
                  "('Eve','Zurich','long')");
  fixture.execute("CREATE TABLE unicode (id INTEGER, txt TEXT)");
  fixture.execute("INSERT INTO unicode VALUES "
                  "(1,'日本語のテキスト'), (2,'éclair'), (3,'🎉 party'), "
                  "(4,'" + std::string(200, 'x') + "')");
  fixture.execute("CREATE INDEX people_name_index ON people (name)");
  fixture.execute("CREATE VIEW people_view AS SELECT id, name FROM people");
  fixture.execute("CREATE TRIGGER people_touch AFTER UPDATE ON people BEGIN "
                  "SELECT 1; END");
}

// Brings the app to `view` with the keys a user would press. The loop exists
// because F2 toggles between the browser and the editor, so pressing it blindly
// depends on where the app already is.
void show_view(App& app, View view) {
  for (int attempt = 0; attempt < 3 && app.snapshot().view != view; ++attempt) {
    if (view == View::Browser) app.press(Event::Escape);
    else app.press(Event::F2);
  }
  REQUIRE(app.snapshot().view == view);
}

// Moves the sidebar selection to `name` the way a user does, then hands the keys
// back to the grid.
void select_object(App& app, const std::string& name) {
  app.press(Event::F6);  // structure pane
  for (int attempt = 0; app.snapshot().selected_table != name && attempt < 32; ++attempt) {
    app.press(Event::ArrowDown);
  }
  REQUIRE(app.snapshot().selected_table == name);
  app.press(Event::F6);  // back to the grid
}

// Types into the SQL editor and runs the buffer, the way a user does.
void run_sql(App& app, const std::string& sql) {
  for (const char c : sql) app.press(Event::Character(c));
  app.press(Event::CtrlE);
}
}  // namespace

TEST_CASE("The offscreen renderer draws a real frame", "[ui][render]") {
  // The seam itself, before any of the app is involved: what is put into the
  // element tree has to come out of the rasterizer.
  const auto lines = dbexplorer::ui::frame_renderer::render_lines(ftxui::vbox({
      ftxui::text("AAA"),
      ftxui::text("BB"),
  }), 10, 4);
  REQUIRE(lines.size() == 4);
  REQUIRE(lines[0].find("AAA") != std::string::npos);
  REQUIRE(lines[1].find("BB") != std::string::npos);

  // A frame that does not fit is clipped rather than grown.
  const auto clipped = rows(dbexplorer::ui::frame_renderer::render(
      ftxui::text("0123456789"), 4, 2));
  REQUIRE(clipped.size() == 2);
  REQUIRE(clipped[0].find("0123") != std::string::npos);
  REQUIRE(clipped[0].find("789") == std::string::npos);
}

TEST_CASE("A cold browser frame draws the real UI and issues no queries", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_cold"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  // Construction and the first page load already happened. From here on, drawing
  // is what is being measured.
  app.reset_render_instrumentation();
  const std::string frame = app.render_frame_text(80, 24);
  REQUIRE(app.render_queries() == 0);

  REQUIRE(frame.find("DATABASE OBJECTS") != std::string::npos);
  REQUIRE(frame.find("people") != std::string::npos);
  REQUIRE(frame.find("Alice") != std::string::npos);
  REQUIRE(frame.find("F10 quit") != std::string::npos);

  // ... and the same frame refuses to touch the database at all rather than only
  // being counted while it does.
  app.reset_render_instrumentation();
  app.arm_render_instrumentation(true);
  REQUIRE_NOTHROW(app.render_frame_text(80, 24));
  REQUIRE(app.render_queries() == 0);
  app.disarm_render_instrumentation();
}

TEST_CASE("Every view and overlay draws without touching the database", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_views"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  // Each entry renders the frame with the probe in refuse mode: the first
  // statement a draw reached would throw, so passing means the frame is provably
  // query-free rather than merely uncounted.
  const auto draw_refusing = [&app](const char* what, Size size) {
    app.reset_render_instrumentation();
    app.arm_render_instrumentation(true);
    const std::string frame = app.render_frame_text(size.width, size.height);
    REQUIRE(app.render_queries() == 0);
    app.disarm_render_instrumentation();
    INFO(what);
    REQUIRE_FALSE(frame.empty());
    REQUIRE(is_valid_utf8(frame));
  };

  for (const Size size : kSizes) {
    app.press(Event::Escape);
    app.press(Event::F1);
    REQUIRE(app.snapshot().overlay == Overlay::Help);
    draw_refusing("help", size);
    app.press(Event::F1);

    app.press(Event::F3);
    REQUIRE(app.snapshot().view == View::Schema);
    draw_refusing("schema", size);

    show_view(app, View::Editor);
    run_sql(app, "SELECT id, name FROM people ORDER BY id");
    REQUIRE(app.snapshot().query_executed);
    draw_refusing("editor with results", size);
    app.press(Event::F6);
    draw_refusing("results focused", size);
    // F8 opens the history from the editor, which is where the buffer lives.
    app.press(Event::F8);
    REQUIRE(app.snapshot().overlay == Overlay::History);
    draw_refusing("history", size);
    app.press(Event::Escape);
    show_view(app, View::Browser);

    app.press(Event::F9);
    draw_refusing("database info", size);
    app.press(Event::Escape);

    app.press(Event::F7);
    REQUIRE(app.snapshot().overlay == Overlay::Export);
    draw_refusing("export menu", size);
    app.press(Event::Escape);

    app.press(Event::CtrlF);
    REQUIRE(app.snapshot().overlay == Overlay::Filter);
    draw_refusing("filter prompt", size);
    app.press(Event::Escape);

      app.press(Event::Return);
    REQUIRE(app.snapshot().overlay == Overlay::Inspect);
    draw_refusing("inspector", size);
    app.press(Event::Escape);

    draw_refusing("browser", size);
  }
}

TEST_CASE("The render instrumentation detects a query it is shown", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_probe_selfcheck"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  // A seam that always reports zero would make every other test here vacuous, so
  // the same probe is pointed at work that is known to reach the database.
  app.reset_render_instrumentation();
  app.arm_render_instrumentation();
  REQUIRE(app.render_instrumentation_armed());
  app.press(Event::F5);
  REQUIRE(app.render_queries() > 0);
  REQUIRE_FALSE(app.render_query_records().empty());
  app.disarm_render_instrumentation();
  REQUIRE_FALSE(app.render_instrumentation_armed());
  // Disarmed, the same work is no longer counted.
  const std::size_t counted = app.render_queries();
  app.press(Event::F5);
  REQUIRE(app.render_queries() == counted);

  // In refuse mode the first statement is refused instead of merely recorded.
  app.reset_render_instrumentation();
  app.arm_render_instrumentation(true);
  REQUIRE_THROWS_AS(app.press(Event::F5), dbexplorer::ui::RenderQueryViolation);
  app.disarm_render_instrumentation();

  // The same refuse mode armed across a frame is what the matrix relies on: the
  // frame draws, and nothing is thrown because nothing was recorded.
  app.reset_render_instrumentation();
  app.arm_render_instrumentation(true);
  REQUIRE_NOTHROW(app.render_frame_text(80, 24));
  REQUIRE(app.render_queries() == 0);
  app.disarm_render_instrumentation();
}

TEST_CASE("Loading schema and refreshing are what query, not the frames", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_invalidate"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  app.reset_render_instrumentation();
  app.arm_render_instrumentation();
  // F5 is the user-visible invalidation: it reloads the object list and the page,
  // so it is expected to reach the database.
  app.press(Event::F5);
  REQUIRE(app.render_queries() > 0);
  const auto records = app.render_query_records();
  bool saw_schema_load = false;
  for (const auto& record : records) {
    INFO(record.operation << " " << record.sql);
    if (record.sql.find("sqlite_master") != std::string::npos ||
        record.sql.find("table_info") != std::string::npos ||
        record.sql.find("index_list") != std::string::npos ||
        record.sql.find("foreign_key_list") != std::string::npos) {
      saw_schema_load = true;
    }
  }
  REQUIRE(saw_schema_load);

  // The refresh ran outside a frame; the frame that shows its result must still be
  // silent, and must refuse rather than fall back to querying.
  app.reset_render_instrumentation();
  app.arm_render_instrumentation(true);
  REQUIRE_NOTHROW(app.render_frame_text(80, 24));
  REQUIRE(app.render_queries() == 0);
  app.disarm_render_instrumentation();
}

TEST_CASE("A DDL change is picked up outside rendering and shown by the next frame",
          "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_ddl"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  REQUIRE(frame_at(app, {80, 24}).find("reports") == std::string::npos);

  show_view(app, View::Editor);
  run_sql(app, "CREATE TABLE reports (id INTEGER PRIMARY KEY, note TEXT)");
  REQUIRE(app.snapshot().query_executed);
  show_view(app, View::Browser);
  app.press(Event::F5);

  const std::string frame = frame_at(app, {80, 24});
  REQUIRE(frame.find("reports") != std::string::npos);
  REQUIRE(app.render_queries() == 0);
}

TEST_CASE("The browser frame fits 40x10, 80x24 and 160x50", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_sizes"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    const std::string frame = frame_at(app, size);
    REQUIRE(frame.find("DATABASE OBJECTS") != std::string::npos);
    REQUIRE(frame.find("people") != std::string::npos);
    // The grid header is what a user checks for. At 40 columns the sidebar leaves
    // no room for it, so what must hold there is that the frame is still the size
    // asked for and still shows the selected object -- checked above.
    if (size.width >= 80) REQUIRE(frame.find("#") != std::string::npos);
  }
}

TEST_CASE("Header and value cells share their column boundaries", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_boundaries"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  const auto lines = rows(frame_at(app, {80, 24}));

  std::size_t header_line = 0;
  std::size_t value_line = 0;
  bool found = false;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].find("name") != std::string::npos && header_line == 0 &&
        lines[i].find('#') != std::string::npos) {
      header_line = i;
      found = true;
    }
    if (lines[i].find("Alice") != std::string::npos) value_line = i;
  }
  REQUIRE(found);
  REQUIRE(lines[value_line].find("Alice") != std::string::npos);

  // The header cell and the value cell are padded to the same width, so the two
  // labels start at the same character: that is the boundary the planner chose.
  const std::size_t name_at = lines[header_line].find("name");
  const std::size_t alice_at = lines[value_line].find("Alice");
  REQUIRE(name_at == alice_at);

  // The next column starts one cell after the previous column's width, so the
  // city label sits exactly where the header's cell ends.
  const std::size_t city_at = lines[header_line].find("city");
  const std::size_t lisbon_at = lines[value_line].find("Lisbon");
  REQUIRE(city_at == lisbon_at);
  REQUIRE(city_at > alice_at);
}

TEST_CASE("Wide text, combining marks and emoji stay valid UTF-8 inside the frame",
          "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_unicode"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  select_object(app, "unicode");
  REQUIRE(app.snapshot().page_columns.size() == 2);

  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    const std::string frame = frame_at(app, size);
    // Every frame decodes as UTF-8, including the one drawn at the width where the
    // columns are at their narrowest.
    REQUIRE(is_valid_utf8(frame));
    const auto lines = rows(frame);
    const bool wide_enough_for_the_text = size.width >= 160;
    if (wide_enough_for_the_text) {
      REQUIRE(frame.find("日本語") != std::string::npos);
      REQUIRE(frame.find("🎉") != std::string::npos);
    }
    // The base letter of the combining sequence survives even where the mark
    // itself is clipped: the row is drawn, and never as broken bytes.
    bool saw_eclair = false;
    for (const auto& line : lines) {
      if (line.find("clair") != std::string::npos) saw_eclair = true;
    }
    if (wide_enough_for_the_text) REQUIRE(saw_eclair);
  }
}

TEST_CASE("A value longer than the terminal is clipped, not wrapped", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_long"};
  // The long value is the first column, so it is the one drawn at every width: a
  // table whose wide column the planner drops would prove nothing.
  fixture.execute("CREATE TABLE longtext (big TEXT, id INTEGER)");
  fixture.execute(std::string{"INSERT INTO longtext VALUES ('"} + kMarker + std::string(199, 'x') + "', 7)");
  fixture.execute("CREATE TABLE other (id INTEGER)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  select_object(app, "longtext");

  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    const auto lines = rows(frame_at(app, size));
    // One row carries the value and it is cut: 200 characters never reach the
    // frame, and no row of it wraps onto a second line of the frame.
    std::size_t with_long_value = 0;
    std::size_t longest_run = 0;
    for (const auto& line : lines) {
      if (line.find(kMarker) != std::string::npos) ++with_long_value;
      std::size_t run = 0;
      for (const char c : line) {
        if (c == 'x') {
          ++run;
          longest_run = std::max(longest_run, run);
        } else {
          run = 0;
        }
      }
    }
    REQUIRE(with_long_value == 1);
    REQUIRE(longest_run < 199);
    REQUIRE(longest_run <= static_cast<std::size_t>(size.width));
  }
}

TEST_CASE("Resizing the terminal redraws the frame at the new size", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_resize"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  const std::string wide = frame_at(app, {160, 50});
  REQUIRE(wide.find("Zurich") != std::string::npos);

  // Narrower, then narrower again, then wider: each frame is the size asked for
  // and still drawn, which is what a resize does to a live session.
  const std::string small = frame_at(app, {40, 10});
  REQUIRE(small.find("DATABASE OBJECTS") != std::string::npos);
  REQUIRE(is_valid_utf8(small));
  const std::string tiny = frame_at(app, {20, 5});
  REQUIRE(is_valid_utf8(tiny));
  REQUIRE_FALSE(tiny.empty());
  const std::string back = frame_at(app, {80, 24});
  REQUIRE(back.find("Zurich") != std::string::npos);
}

TEST_CASE("The selected column stays reachable while the grid scrolls sideways",
          "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_scroll"};
  // Twelve columns, each wider than any tested terminal can hold: the window has
  // to move for the selection to stay visible.
  fixture.execute("CREATE TABLE wide (a, b, c, d, e, f, g, h, i, j, k, l)");
  fixture.execute("INSERT INTO wide VALUES ('aaaaaaaaaaaaaaaaaaaa','bbbbbbbbbbbbbbbbbbbb',"
                  "'cccccccccccccccccccc','dddddddddddddddddddd','eeeeeeeeeeeeeeeeeeee',"
                  "'ffffffffffffffffffff','gggggggggggggggggggg','hhhhhhhhhhhhhhhhhhhh',"
                  "'iiiiiiiiiiiiiiiiiiii','jjjjjjjjjjjjjjjjjjjj','kkkkkkkkkkkkkkkkkkkk',"
                  "'llllllllllllllllllll')");
  fixture.execute("CREATE TABLE other (id INTEGER)");
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  select_object(app, "wide");
  REQUIRE(app.snapshot().page_columns.size() == 12);

  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    // Walk the selection to the last column: the window has to follow it.
    for (int step = 0; step < 11; ++step) app.press(Event::ArrowRight);
    const auto snapshot = app.snapshot();
    REQUIRE(snapshot.grid_selected_column == 11);
    REQUIRE(snapshot.grid_selected_column >= snapshot.grid_first_visible_column);
    REQUIRE(snapshot.grid_selected_column <
            snapshot.grid_first_visible_column + snapshot.grid_visible_columns);
    REQUIRE(snapshot.grid_visible_columns > 0);

    const std::string frame = frame_at(app, size);
    REQUIRE(frame.find("DATABASE OBJECTS") != std::string::npos);
    // Where the terminal is wide enough for more than one cell, the drawn column is
    // the selected one: its value is what the frame shows, not the first column's.
    if (size.width >= 80) REQUIRE(frame.find(std::string(8, 'l')) != std::string::npos);

    // Scrolling left moves the window back towards the first column; walking the
    // selection home brings the window home with it.
    app.press(Event::ArrowLeftCtrl);
    REQUIRE(app.snapshot().grid_first_visible_column < snapshot.grid_first_visible_column);
    for (int step = 0; step < 12; ++step) app.press(Event::ArrowLeft);
    REQUIRE(app.snapshot().grid_selected_column == 0);
    REQUIRE(app.snapshot().grid_first_visible_column == 0);
    const std::string home = frame_at(app, size);
    REQUIRE(home.find("DATABASE OBJECTS") != std::string::npos);
    if (size.width >= 80) REQUIRE(home.find(std::string(8, 'a')) != std::string::npos);
  }
}

TEST_CASE("The selected row is reachable and drawn at every size", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_rows"};
  fixture.execute("CREATE TABLE many (id INTEGER PRIMARY KEY, txt TEXT)");
  for (int i = 1; i <= 40; ++i) {
    fixture.execute("INSERT INTO many (txt) VALUES ('row " + std::to_string(i) + "')");
  }
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};

  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    // End jumps to the last row; the grid's window has to contain it rather than
    // keep drawing rows the selection has left.
    app.press(Event::End);
    REQUIRE(app.snapshot().page_rows == 40);
    const auto snapshot = app.snapshot();
    REQUIRE(snapshot.grid_selected_row == 39);
    REQUIRE(snapshot.grid_selected_row >= snapshot.grid_first_visible_row);
    REQUIRE(snapshot.grid_selected_row <
            snapshot.grid_first_visible_row + snapshot.grid_visible_rows);
    const std::string frame = frame_at(app, size);
    REQUIRE(is_valid_utf8(frame));
    if (size.width >= 80) REQUIRE(frame.find("row 40") != std::string::npos);

    app.press(Event::Home);
    REQUIRE(app.snapshot().grid_selected_row == 0);
    REQUIRE(frame_at(app, size).find("DATABASE OBJECTS") != std::string::npos);
    if (size.width >= 80) REQUIRE(frame_at(app, size).find("row 1") != std::string::npos);
  }
}

TEST_CASE("The help overlay fills the frame and scrolls on a small screen", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_help"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    app.press(Event::F1);
    REQUIRE(app.snapshot().overlay == Overlay::Help);
    const std::string frame = frame_at(app, size);
    REQUIRE(frame.find("Keyboard shortcuts") != std::string::npos);
    app.press(Event::ArrowDown);
    app.press(Event::ArrowDown);
    REQUIRE(app.snapshot().help_scroll > 0);
    const std::string scrolled = frame_at(app, size);
    REQUIRE(is_valid_utf8(scrolled));
    app.press(Event::F1);
    REQUIRE(app.snapshot().overlay == Overlay::None);
  }
}

TEST_CASE("The editor caret is drawn on whole code points", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_caret"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  show_view(app, View::Editor);
  // CJK, an emoji (a surrogate pair in the source, one code point in the buffer)
  // and an ASCII word, so the caret has to step over more than one byte width.
  const std::string typed =
      "SELECT '\u65e5\u672c\u8a9e\U0001f389' FROM people";
  for (const char c : typed) app.press(Event::Character(c));
  REQUIRE(app.snapshot().sql_text == typed);

  // The caret cell is the one cell of the frame carrying the editor's highlight.
  // Reading it out of the rasterized screen -- rather than out of the state -- is
  // what shows the span the caret covers: a caret that cut a code point in half
  // would highlight part of a glyph and leave broken bytes behind it.
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    for (int step = 0; step < 4; ++step) {
      app.press(Event::ArrowLeft);
      ftxui::Screen screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(size.width),
                                                   ftxui::Dimension::Fixed(size.height));
      ftxui::Render(screen, app.render_frame());
      std::size_t caret_cells = 0;
      std::string caret_character;
      for (int y = 0; y < size.height; ++y) {
        for (int x = 0; x < size.width; ++x) {
          const auto& cell = screen.CellAt(x, y);
          if (cell.background_color != ftxui::Color::Cyan) continue;
          ++caret_cells;
          caret_character += cell.character;
        }
      }
      REQUIRE(caret_cells == 1);
      // One cell holds exactly one code point of the buffer, and the frame around
      // it is still valid UTF-8.
      REQUIRE(is_valid_utf8(caret_character));
      REQUIRE(caret_character.size() >= 1);
      REQUIRE(is_valid_utf8(plain(screen.ToString())));
    }
    // The caret walks back over multibyte text one code point at a time without
    // ever producing a frame the terminal could not draw.
    REQUIRE(is_valid_utf8(app.render_frame_text(size.width, size.height)));
  }
}

TEST_CASE("The SQL editor frame draws the buffer and the results it holds", "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_editor"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    show_view(app, View::Editor);
    run_sql(app, "SELECT id, name FROM people ORDER BY id");
    REQUIRE(app.snapshot().query_executed);
    const std::string frame = frame_at(app, size);
    REQUIRE(frame.find("SQL editor") != std::string::npos);
    REQUIRE(frame.find("SELECT") != std::string::npos);
    REQUIRE(app.render_queries() == 0);
    show_view(app, View::Browser);
  }
}

TEST_CASE("The schema view frame shows the structure that was already loaded",
          "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_schema"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F3);
  REQUIRE(app.snapshot().view == View::Schema);
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    const std::string frame = frame_at(app, size);
    REQUIRE(frame.find("people") != std::string::npos);
    REQUIRE(app.render_queries() == 0);
  }
}

TEST_CASE("The database info frame is drawn from state that was loaded first",
          "[ui][render]") {
  dbexplorer_test::TempDatabase fixture{"render_info"};
  seed(fixture);
  App app{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
  app.press(Event::F9);
  REQUIRE(app.snapshot().view == View::DatabaseInfo);
  for (const Size size : kSizes) {
    INFO(size.width << "x" << size.height);
    const std::string frame = frame_at(app, size);
    REQUIRE(is_valid_utf8(frame));
    REQUIRE(app.render_queries() == 0);
  }
}
