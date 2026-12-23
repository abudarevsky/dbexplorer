#include "catch_amalgamated.hpp"

#include "dbexplorer/ui/table_layout.hpp"

namespace layout = dbexplorer::ui::table_layout;

TEST_CASE("Wide scripts occupy two cells and combining marks none", "[layout]") {
  REQUIRE(layout::text_cells("abc") == 3);
  REQUIRE(layout::text_cells("\u6570\u636e\u5e93") == 6);       // CJK
  REQUIRE(layout::text_cells("\U0001F600\U0001F600") == 4);      // emoji
  REQUIRE(layout::text_cells("e\u0301") == 1);                    // e + combining acute
  REQUIRE(layout::text_cells("") == 0);
}

TEST_CASE("Truncation never splits a code point", "[layout]") {
  const std::string wide = "\u6570\u636e\u5e93\u30c6\u30b9\u30c8";
  const std::string cut = layout::truncate_to_cells(wide, 5);
  REQUIRE(layout::text_cells(cut) <= 5);
  REQUIRE(cut == "\u6570\u636e");
  REQUIRE(layout::fit_to_cells("abc", 5, false) == "abc  ");
  REQUIRE(layout::fit_to_cells("abc", 5, true) == "  abc");
  // A truncated value is marked so it is not mistaken for the whole value.
  REQUIRE(layout::fit_to_cells("abcdefgh", 3, false).size() == 3);
}

TEST_CASE("Fitting pads to the requested width", "[layout]") {
  REQUIRE(layout::text_cells(layout::fit_to_cells("\u6570\u636e", 6, false)) == 6);
}

TEST_CASE("A wide table shows fewer columns on a small terminal", "[layout]") {
  const std::vector<std::size_t> natural(10, 12);
  const auto small = layout::plan_columns(natural, 40, 0);
  const auto medium = layout::plan_columns(natural, 80, 0);
  const auto large = layout::plan_columns(natural, 160, 0);
  REQUIRE_FALSE(small.empty());
  REQUIRE(small.widths.size() < medium.widths.size());
  REQUIRE(medium.widths.size() < large.widths.size());
  // Nothing overflows the space it was given.
  for (const auto* plan : {&small, &medium, &large}) {
    std::size_t used = 1;
    for (const auto width : plan->widths) used += width + 1;
    REQUIRE(used <= (plan == &small ? 40u : plan == &medium ? 80u : 160u));
  }
  REQUIRE(small.hidden_columns == 10 - small.widths.size());
}

TEST_CASE("The selected column stays visible", "[layout]") {
  const std::vector<std::size_t> natural = {10, 10, 10, 40, 10, 10, 10, 10, 10, 10};
  for (std::size_t selected = 0; selected < natural.size(); ++selected) {
    const auto plan = layout::plan_columns(natural, 60, selected);
    REQUIRE_FALSE(plan.empty());
    const bool selected_visible = selected >= plan.first_column &&
                                  selected < plan.first_column + plan.widths.size();
    REQUIRE(selected_visible);
  }
}

TEST_CASE("A terminal too narrow for one column still shows something", "[layout]") {
  const std::vector<std::size_t> natural(5, 12);
  const auto plan = layout::plan_columns(natural, 8, 4);
  REQUIRE(plan.widths.size() == 1);
  REQUIRE(plan.first_column == 4);
  REQUIRE(plan.hidden_columns == 4);

  const auto nothing = layout::plan_columns(natural, 0, 0);
  REQUIRE(nothing.empty());
}

TEST_CASE("A fitted cell is exactly as wide as it claims", "[layout][unicode]") {
  using dbexplorer::ui::table_layout::fit_to_cells;
  using dbexplorer::ui::table_layout::text_cells;

  // The reported bug: two wide characters in two cells came back as a single
  // `~`, one cell, so every column after it sat one cell to the left.
  REQUIRE(text_cells(fit_to_cells("\u754c\u754c", 2, false)) == 2);
  REQUIRE(text_cells(fit_to_cells("\u754c\u754c", 3, false)) == 3);
  REQUIRE(text_cells(fit_to_cells("abc", 5, false)) == 5);
  REQUIRE(text_cells(fit_to_cells("abc", 5, true)) == 5);
  // A single wide character in a one-cell column cannot be shown; the column is
  // still exactly one cell wide.
  REQUIRE(text_cells(fit_to_cells("\u754c", 1, false)) == 1);
  REQUIRE(text_cells(fit_to_cells("", 4, false)) == 4);
  // An ellipsis that does not fit still leaves the column exact.
  REQUIRE(text_cells(fit_to_cells("abcd", 2, false)) == 2);
}

TEST_CASE("A code point is measured in bytes of one character", "[layout][unicode]") {
  using dbexplorer::ui::table_layout::code_point_length;

  REQUIRE(code_point_length("abc", 0) == 1);
  REQUIRE(code_point_length("a\u00e9", 0) == 1);   // two-byte
  REQUIRE(code_point_length("a\u754c", 1) == 3);   // three-byte CJK
  REQUIRE(code_point_length("a\U0001F600", 1) == 4);
  // A truncated tail reports what is left, so a caller never runs past the end.
  REQUIRE(code_point_length("a\u754c", 2) == 1);
  REQUIRE(code_point_length("", 0) == 0);
}

TEST_CASE("Combining marks and joined emoji are measured as documented",
          "[layout][unicode][limits]") {
  using dbexplorer::ui::table_layout::text_cells;

  // A combining acute takes no cell of its own: `e` + U+0301 is one column.
  REQUIRE(text_cells("e\u0301") == 1);
  // A zero-width joiner and a variation selector are ignored too.
  REQUIRE(text_cells("\u200d") == 0);
  REQUIRE(text_cells("\ufe0f") == 0);
  // A heart with an emoji variation selector is two cells, which is what a
  // terminal draws.
  REQUIRE(text_cells("\u2764\ufe0f") == 2);
  // Documented limit: a joined emoji sequence is measured as the sum of its
  // parts — heart + joiner + fire is four cells here where the terminal draws
  // two. Recognising whole grapheme clusters needs a table this project does not
  // carry, so the count can over-report rather than under-report; an over-wide
  // cell costs a column of space, an under-wide one shifts every column after it.
  REQUIRE(text_cells("\u2764\u200d\u1f525") == 4);
}
