#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace dbexplorer::ui {
// The layout model lives in its own namespace so grid code can say
// `table_layout::` instead of colliding with the widget helpers.
namespace table_layout {

// Terminal cell geometry for grids.
//
// Widths used to be counted in characters and the visible window was a fixed
// eight columns. Both are wrong on a real terminal: CJK and emoji occupy two
// cells, combining marks none, and a wide table needs fewer, wider columns.
// Everything here counts *cells* and never looks at bytes again.

// Display width of one code point at `text[offset]`, in terminal cells.
[[nodiscard]] int cell_width_at(std::string_view text, std::size_t offset);
// Total display width of `text`, in cells.
[[nodiscard]] std::size_t text_cells(std::string_view text);
// Bytes of the code point that starts at `text[offset]`, clamped to the end of
// `text`. Highlighting or splitting a string anywhere but at a value this returns
// cuts a character in half: four bytes is three characters in ASCII and part of a
// CJK glyph.
[[nodiscard]] std::size_t code_point_length(std::string_view text, std::size_t offset);
// Prefix of `text` that fits in `cells`, cut on a code point boundary.
[[nodiscard]] std::string truncate_to_cells(std::string_view text, std::size_t cells);
// `text` padded or aligned to exactly `cells` cells.
[[nodiscard]] std::string fit_to_cells(std::string_view text, std::size_t cells, bool align_right);

// Which columns are visible and how wide each one is.
struct ColumnPlan {
  // Index of the first visible column.
  std::size_t first_column = 0;
  // Widths of the visible columns, in cells.
  std::vector<std::size_t> widths;
  // Number of columns that could not be shown at all.
  std::size_t hidden_columns = 0;
  [[nodiscard]] bool empty() const { return widths.empty(); }
};

// Plans a grid layout: `natural_widths` are the widths each column would like,
// `available_cells` is the room left after chrome, and `selected` is the column
// the user has highlighted (it is kept visible, and gets room when it is wide).
[[nodiscard]] ColumnPlan plan_columns(const std::vector<std::size_t>& natural_widths,
                                      std::size_t available_cells,
                                      std::size_t selected);

}  // namespace table_layout
}  // namespace dbexplorer::ui
