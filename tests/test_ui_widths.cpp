// T18: manual column widths and practical full-value / help / info panels.
//
// The widths a key sets live in the session only: nothing is persisted, every
// table and column keeps its own entry, and the planner clamps to the same
// bounds the keys do. The three text panels -- the full-value inspector, the
// help overlay and the database info view -- must stay usable when their
// content is longer than the terminal: the inspector wraps and scrolls, help
// and info scroll with their hint lines pinned. Every frame these tests draw is
// checked at the three terminal sizes the renderer matrix uses, including the
// 40x10 phone-ish one and a CJK value that occupies two cells per glyph.

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include <ftxui/component/event.hpp>

#include "catch_amalgamated.hpp"
#include "test_fixture.hpp"

#include "dbexplorer/ui/app.hpp"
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

// The frame the app would show at `size`, checked to really be that size: no row
// wider than the terminal, no rows beyond it, and valid UTF-8 throughout.
std::string frame_at(App& app, Size size) {
  const std::string frame = app.render_frame_text(size.width, size.height);
  const auto lines = rows(frame);
  REQUIRE_FALSE(lines.empty());
  REQUIRE(lines.size() <= static_cast<std::size_t>(size.height));
  for (const auto& line : lines) {
    REQUIRE(dbexplorer::ui::table_layout::text_cells(line) <=
            static_cast<std::size_t>(size.width));
  }
  REQUIRE(is_valid_utf8(frame));
  return frame;
}

bool contains(const std::string& frame, const std::string& needle) {
  return plain(frame).find(needle) != std::string::npos;
}

App make_app(dbexplorer_test::TempDatabase& fixture) {
  return App{fixture.path(), false, dbexplorer_test::isolated_history_path(fixture.path())};
}
}  // namespace

TEST_CASE("Manual widths set, clamp and reset on the selected column", "[ui][widths]") {
  dbexplorer_test::TempDatabase fixture("widths_set");
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, description TEXT)");
  fixture.execute("INSERT INTO t (description) VALUES ('ab'), ('cd')");
  App app = make_app(fixture);

  // Natural widths: the id header is shorter than the minimum, the description
  // column wants its eleven header cells.
  auto widths = app.snapshot().grid_column_widths;
  REQUIRE(widths.size() == 2);
  REQUIRE(widths[0] == 4);
  REQUIRE(widths[1] == 11);

  app.press(Event::ArrowRight);
  REQUIRE(app.snapshot().grid_selected_column == 1);

  for (int i = 0; i < 3; ++i) app.press(Event::Character('='));
  widths = app.snapshot().grid_column_widths;
  REQUIRE(widths[1] == 14);
  REQUIRE(app.snapshot().status.find("width: 14 cells") != std::string::npos);

  // Clamped at both ends: no key sequence can push a column out of bounds.
  for (int i = 0; i < 20; ++i) app.press(Event::Character('-'));
  REQUIRE(app.snapshot().grid_column_widths[1] == 4);
  for (int i = 0; i < 60; ++i) app.press(Event::Character('='));
  REQUIRE(app.snapshot().grid_column_widths[1] == 48);

  // '0' returns the selected column to its natural width.
  app.press(Event::Character('0'));
  REQUIRE(app.snapshot().grid_column_widths[1] == 11);
  REQUIRE(app.snapshot().status.find("natural width") != std::string::npos);
}

TEST_CASE("Manual widths are per column, per table, and never persisted", "[ui][widths]") {
  dbexplorer_test::TempDatabase fixture("widths_scope");
  fixture.execute("CREATE TABLE alpha (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("CREATE TABLE beta (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO alpha (v) VALUES ('x')");
  fixture.execute("INSERT INTO beta (v) VALUES ('y')");
  App app = make_app(fixture);
  REQUIRE(app.snapshot().selected_table == "alpha");

  app.press(Event::ArrowRight);  // the v column
  for (int i = 0; i < 5; ++i) app.press(Event::Character('='));
  REQUIRE(app.snapshot().grid_column_widths[1] == 9);

  // The same column name in another table keeps its own natural width: the
  // manual entry is keyed by table and column, so nothing leaks across.
  app.press(Event::F6);
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().selected_table == "beta");
  app.press(Event::F6);
  REQUIRE(app.snapshot().grid_column_widths[1] == 4);

  // Back on alpha the session keeps the manual width.
  app.press(Event::F6);
  app.press(Event::ArrowUp);
  app.press(Event::F6);
  REQUIRE(app.snapshot().selected_table == "alpha");
  REQUIRE(app.snapshot().grid_column_widths[1] == 9);

  // '*' returns every column of the session to natural.
  app.press(Event::Character('*'));
  REQUIRE(app.snapshot().grid_column_widths[0] == 4);
  REQUIRE(app.snapshot().grid_column_widths[1] == 4);
  REQUIRE(app.snapshot().status.find("All column widths back to natural") !=
          std::string::npos);

  // A fresh session on the same file measures every column again: the widths
  // were never written anywhere.
  App fresh = make_app(fixture);
  REQUIRE(fresh.snapshot().grid_column_widths[1] == 4);
}

TEST_CASE("A widened column reshapes the window; scrolling moves it", "[ui][widths][frame]") {
  dbexplorer_test::TempDatabase fixture("widths_frame");
  fixture.execute("CREATE TABLE wide_t (id INTEGER PRIMARY KEY, col_a TEXT, col_b TEXT, "
                  "col_c TEXT, col_d TEXT, col_e TEXT, col_f TEXT)");
  fixture.execute("INSERT INTO wide_t (col_a, col_b, col_c, col_d, col_e, col_f) "
                  "VALUES ('x','x','x','x','x','x')");
  App app = make_app(fixture);

  // At 80x24 the last column does not fit even at natural widths; at 160x50
  // everything fits. Both are checked before and after the width change.
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "col_e"));
    REQUIRE_FALSE(contains(frame, "col_f"));
  }
  {
    const auto frame = frame_at(app, kSizes[2]);
    REQUIRE(contains(frame, "col_f"));
  }

  // Widen the selected column (col_a) well past its natural width.
  app.press(Event::ArrowRight);
  for (int i = 0; i < 15; ++i) app.press(Event::Character('='));
  REQUIRE(app.snapshot().grid_column_widths[1] == 20);

  // The wide column takes room from its neighbours: col_c is still shown, the
  // columns after it are pushed out of the 80x24 window.
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "col_a"));
    REQUIRE(contains(frame, "col_c"));
    REQUIRE_FALSE(contains(frame, "col_d"));
  }
  // The wide terminal still shows everything: the manual width is respected,
  // not clipped, wherever there is room for it.
  {
    const auto frame = frame_at(app, kSizes[2]);
    REQUIRE(contains(frame, "col_a"));
    REQUIRE(contains(frame, "col_f"));
  }
  // The phone-ish size still draws a valid frame: the small-terminal fallback.
  { const auto frame = frame_at(app, kSizes[0]); REQUIRE_FALSE(frame.empty()); }
  // Rendering resizes the app, so the window assertions below start from the
  // 80x24 size they were planned at.
  frame_at(app, kSizes[1]);

  // One page right slides the window onto the columns the wide one pushed out.
  app.press(Event::ArrowRightCtrl);
  REQUIRE(app.snapshot().grid_first_visible_column == 3);
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "col_d"));
    REQUIRE(contains(frame, "col_f"));
  }

  // Resetting the width keeps the window where the scroll left it. The
  // selection is still on col_a, the column that was widened.
  app.press(Event::Character('0'));
  REQUIRE(app.snapshot().grid_column_widths[1] == 5);
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "col_f"));
  }
}

TEST_CASE("Unicode values are measured and widened in cells", "[ui][widths][unicode]") {
  dbexplorer_test::TempDatabase fixture("widths_unicode");
  fixture.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO u (v) VALUES ('数据'), ('x')");
  App app = make_app(fixture);

  // Two CJK glyphs occupy four cells, so the natural width is four, not two.
  auto widths = app.snapshot().grid_column_widths;
  REQUIRE(widths[1] == 4);

  app.press(Event::ArrowRight);
  app.press(Event::Character('='));
  REQUIRE(app.snapshot().grid_column_widths[1] == 5);

  // The value reaches the screen at every size without cutting a glyph in half.
  for (const auto& size : kSizes) {
    const auto frame = frame_at(app, size);
    REQUIRE(is_valid_utf8(frame));
    if (size.width >= 80) REQUIRE(contains(frame, "数据"));
  }
}

TEST_CASE("A long value wraps and scrolls fully in the inspector", "[ui][widths][inspector]") {
  dbexplorer_test::TempDatabase fixture("widths_inspect");
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
  fixture.execute("INSERT INTO t (v) VALUES ('" + std::string(1500, 'a') + "TAIL_END_ZX')");
  App app = make_app(fixture);

  app.press(Event::ArrowRight);  // the v column
  app.press(Event::Return);      // inspect the full value
  REQUIRE(app.snapshot().overlay == Overlay::Inspect);

  // The value is wrapped at the box width, so at 80x24 the tail is more than a
  // screen away and only scrolling reaches it.
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE_FALSE(contains(frame, "TAIL_END_ZX"));
    REQUIRE(contains(frame, "of"));  // the scroll indicator names the full length
    app.press(Event::End);
    const auto scrolled = frame_at(app, kSizes[1]);
    REQUIRE(contains(scrolled, "TAIL_END_ZX"));
    app.press(Event::Home);
    REQUIRE_FALSE(contains(frame_at(app, kSizes[1]), "TAIL_END_ZX"));
  }
  // Page scrolling reaches the same place in fewer presses.
  {
    app.press(Event::PageDown);
    app.press(Event::PageDown);
    app.press(Event::PageDown);
    REQUIRE(contains(frame_at(app, kSizes[1]), "TAIL_END_ZX"));
  }
  // The phone-ish size wraps narrower and scrolls to the same tail.
  {
    const auto frame = frame_at(app, kSizes[0]);
    REQUIRE_FALSE(contains(frame, "TAIL_END_ZX"));
    app.press(Event::End);
    REQUIRE(contains(frame_at(app, kSizes[0]), "TAIL_END_ZX"));
  }
  // Escape closes the overlay and a fresh inspection starts at the top.
  app.press(Event::Escape);
  REQUIRE(app.snapshot().overlay == Overlay::None);
  app.press(Event::Return);
  REQUIRE_FALSE(contains(frame_at(app, kSizes[1]), "TAIL_END_ZX"));
}

TEST_CASE("The help list scrolls to its last line", "[ui][widths][help]") {
  dbexplorer_test::TempDatabase fixture("widths_help");
  fixture.execute("CREATE TABLE t (id INTEGER PRIMARY KEY)");
  App app = make_app(fixture);

  app.press(Event::F1);
  REQUIRE(app.snapshot().overlay == Overlay::Help);
  REQUIRE(app.snapshot().help_scroll == 0);

  // The shortcut list is longer than the 80x24 window: the first line is shown,
  // the last one is not, and the scroll indicator says so.
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "Toggle this help"));
    REQUIRE_FALSE(contains(frame, "Execute the SQL editor buffer"));
    REQUIRE(contains(frame, "of"));
  }
  // End jumps to the last line; Home returns to the first.
  app.press(Event::End);
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "Execute the SQL editor buffer"));
    REQUIRE_FALSE(contains(frame, "Toggle this help"));
  }
  app.press(Event::Home);
  REQUIRE(contains(frame_at(app, kSizes[1]), "Toggle this help"));
  // Arrow keys step the window one line at a time.
  app.press(Event::ArrowDown);
  REQUIRE(app.snapshot().help_scroll == 1);
  app.press(Event::ArrowUp);
  REQUIRE(app.snapshot().help_scroll == 0);
  // The phone-ish size still draws and still scrolls.
  {
    const auto frame = frame_at(app, kSizes[0]);
    REQUIRE_FALSE(frame.empty());
    app.press(Event::PageDown);
    REQUIRE(app.snapshot().help_scroll > 0);
  }
  // F1 toggles the overlay closed.
  app.press(Event::F1);
  REQUIRE(app.snapshot().overlay == Overlay::None);
}

TEST_CASE("The info panel scrolls to its last table and keeps the hint pinned",
          "[ui][widths][info]") {
  dbexplorer_test::TempDatabase fixture("widths_info");
  for (int i = 0; i < 30; ++i) {
    fixture.execute(std::string("CREATE TABLE t") + (i < 10 ? "0" : "") +
                    std::to_string(i) + " (id INTEGER PRIMARY KEY)");
  }
  App app = make_app(fixture);

  app.press(Event::F9);
  REQUIRE(app.snapshot().view == View::DatabaseInfo);

  // The list of thirty tables is longer than the 80x24 window: the first table
  // is visible, the last is not, and the hint line naming the keys is.
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "ROWS PER TABLE"));
    REQUIRE(contains(frame, "t00"));
    REQUIRE_FALSE(contains(frame, "t29"));
    REQUIRE(contains(frame, "c count rows"));
  }
  // End scrolls to the last table; the hint line stays pinned below it.
  app.press(Event::End);
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "t29"));
    REQUIRE_FALSE(contains(frame, "ROWS PER TABLE"));
    REQUIRE(contains(frame, "c count rows"));
  }
  // Home returns to the top of the list.
  app.press(Event::Home);
  {
    const auto frame = frame_at(app, kSizes[1]);
    REQUIRE(contains(frame, "ROWS PER TABLE"));
    REQUIRE_FALSE(contains(frame, "t29"));
  }
  // The phone-ish size shows four body lines and still reaches the last table.
  {
    const auto frame = frame_at(app, kSizes[0]);
    REQUIRE_FALSE(contains(frame, "t29"));
    app.press(Event::End);
    REQUIRE(contains(frame_at(app, kSizes[0]), "t29"));
    REQUIRE(contains(frame_at(app, kSizes[0]), "c count rows"));
  }
  // A fresh measurement opens the panel at the top again.
  app.press(Event::F5);
  REQUIRE(contains(frame_at(app, kSizes[1]), "ROWS PER TABLE"));
}
