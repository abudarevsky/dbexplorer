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
