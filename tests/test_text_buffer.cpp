// Regression coverage for R13: each editable field owns its own buffer and the
// cursor never splits a UTF-8 character.
#include "catch_amalgamated.hpp"

#include "dbexplorer/services/text_buffer.hpp"

using dbexplorer::services::TextBuffer;

TEST_CASE("Editing one buffer never touches another", "[text]") {
  TextBuffer sql;
  TextBuffer filter;
  sql.set("SELECT 1");
  filter.set("abc");

  filter.erase_backward();

  REQUIRE(filter.text() == "ab");
  // The SQL editor text and its cursor are untouched by the filter keystroke.
  REQUIRE(sql.text() == "SELECT 1");
  REQUIRE(sql.cursor() == sql.size());
}

TEST_CASE("Cursor moves one UTF-8 character at a time", "[text]") {
  TextBuffer buffer;
  buffer.set("aée中");  // 1 + 2 + 1 + 3 bytes
  buffer.move_home();
  buffer.move_right();
  REQUIRE(buffer.column() == 1);
  buffer.move_right();
  REQUIRE(buffer.column() == 2);
  buffer.move_left();
  REQUIRE(buffer.column() == 1);
  buffer.erase_backward();
  REQUIRE(buffer.text() == "ée中");
}

TEST_CASE("Backspace deletes a whole multibyte character", "[text]") {
  TextBuffer buffer;
  buffer.set("café");
  buffer.set_cursor(buffer.size());
  buffer.erase_backward();
  REQUIRE(buffer.text() == "caf");
  buffer.set("日本語");
  buffer.set_cursor(buffer.size());
  buffer.erase_backward();
  REQUIRE(buffer.text() == "日本");
  buffer.set("emoji😀");
  buffer.set_cursor(buffer.size());
  buffer.erase_backward();
  REQUIRE(buffer.text() == "emoji");
}

TEST_CASE("Delete forward keeps the cursor on a character boundary", "[text]") {
  TextBuffer buffer;
  buffer.set("abçde");
  buffer.set_cursor(2);
  buffer.erase_forward();
  REQUIRE(buffer.text() == "abde");
  REQUIRE(buffer.cursor() == 2);
  // Deleting at the end is a no-op.
  buffer.set_cursor(buffer.size());
  buffer.erase_forward();
  REQUIRE(buffer.text() == "abde");
}

TEST_CASE("Line movement keeps the column and clamps at the edges", "[text]") {
  TextBuffer buffer;
  buffer.set("one\ntwothree\nx");
  buffer.set_cursor(0);
  buffer.move_line(1);
  REQUIRE(buffer.line() == 1);
  REQUIRE(buffer.column() == 0);
  buffer.move_right();
  buffer.move_right();
  REQUIRE(buffer.column() == 2);
  buffer.move_line(1);
  REQUIRE(buffer.line() == 2);
  REQUIRE(buffer.column() == 1);  // clamped to the shorter line
  buffer.move_line(-1);
  REQUIRE(buffer.line() == 1);
  REQUIRE(buffer.column() == 1);
  buffer.move_line(-5);
  REQUIRE(buffer.line() == 0);
  buffer.move_line(5);
  REQUIRE(buffer.line() == 2);
}

TEST_CASE("Home and End work per line", "[text]") {
  TextBuffer buffer;
  buffer.set("first\nsecond");
  buffer.set_cursor(buffer.size());
  REQUIRE(buffer.column() == 6);
  buffer.move_home();
  REQUIRE(buffer.cursor() == 6);
  buffer.move_end();
  REQUIRE(buffer.cursor() == buffer.size());
}

TEST_CASE("Insertion at a multibyte boundary stays valid", "[text]") {
  TextBuffer buffer;
  buffer.set("ab");
  buffer.set_cursor(1);
  buffer.insert("é");
  REQUIRE(buffer.text() == "aéb");
  REQUIRE(buffer.cursor() == 3);
  REQUIRE(buffer.column() == 2);
}
