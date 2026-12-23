#include "dbexplorer/ui/table_layout.hpp"

namespace dbexplorer::ui::table_layout {
namespace {

constexpr std::size_t kSeparatorCells = 1;  // the space between two columns
constexpr std::size_t kMinCells = 3;        // below this a column is unreadable

// Code point ranges that occupy two cells on a terminal. The list is the usual
// practical subset: CJK, Hangul, Kana, and the emoji blocks.
bool wide_code_point(unsigned int code) {
  return (code >= 0x1100 && code <= 0x115F)    // Hangul Jamo
         || (code >= 0x2E80 && code <= 0x303E)  // CJK radicals, punctuation
         || (code >= 0x3041 && code <= 0x33FF)  // Kana, CJK compatibility
         || (code >= 0x3400 && code <= 0x4DBF)  // CJK extension A
         || (code >= 0x4E00 && code <= 0x9FFF)  // CJK unified
         || (code >= 0xA000 && code <= 0xA4CF)  // Yi
         || (code >= 0xAC00 && code <= 0xD7A3)  // Hangul syllables
         || (code >= 0xF900 && code <= 0xFAFF)  // CJK compatibility
         || (code >= 0xFE30 && code <= 0xFE4F)  // CJK compatibility forms
         || (code >= 0xFF00 && code <= 0xFF60)  // fullwidth forms
         || (code >= 0xFFE0 && code <= 0xFFE6)
         || (code >= 0x2600 && code <= 0x27BF)  // misc symbols and dingbats
         || (code >= 0x2B00 && code <= 0x2BFF)  // arrows and stars used as emoji
         || (code >= 0x1F300 && code <= 0x1F64F)  // emoji
         || (code >= 0x1F900 && code <= 0x1F9FF)
         || (code >= 0x20000 && code <= 0x2FFFD);
}

// Decodes one code point starting at `offset`. Returns its width; `length`
// receives the number of bytes consumed.
int decode(std::string_view text, std::size_t offset, std::size_t& length) {
  const unsigned char lead = static_cast<unsigned char>(text[offset]);
  std::size_t bytes = 1;
  unsigned int code = lead;
  if ((lead & 0xE0) == 0xC0) {
    bytes = 2;
  } else if ((lead & 0xF0) == 0xE0) {
    bytes = 3;
  } else if ((lead & 0xF8) == 0xF0) {
    bytes = 4;
  }
  if (offset + bytes > text.size()) {
    length = 1;  // truncated sequence: consume what is there
    return 0;
  }
  // Manual decode so the model does not depend on a library for this.
  unsigned int value = lead & (0xFF >> (bytes + 1));
  for (std::size_t i = 1; i < bytes; ++i) {
    value = (value << 6) | (static_cast<unsigned char>(text[offset + i]) & 0x3F);
  }
  code = value;
  length = bytes;

  // Combining marks and zero-width characters take no room of their own.
  if (code == 0x0300 || (code >= 0x0300 && code <= 0x036F)) return 0;
  if (code == 0x200B || code == 0x200D || code == 0xFEFF) return 0;
  if (code == 0x20E3) return 0;  // variation selector-16 (emoji keys)
  if (code == 0xFE0F) return 0;  // variation selector-16: selects emoji style
  if ((code >= 0x1F3FB && code <= 0x1F3FF)) return 0;  // skin tone modifiers
  return wide_code_point(code) ? 2 : 1;
}

}  // namespace

std::size_t code_point_length(std::string_view text, std::size_t offset) {
  if (offset >= text.size()) return 0;
  std::size_t length = 0;
  decode(text, offset, length);
  // `decode` reports one byte for a truncated sequence so the caller always
  // makes progress; clamp so a cut never runs past the end.
  if (length == 0 || offset + length > text.size()) length = 1;
  return length;
}

int cell_width_at(std::string_view text, std::size_t offset) {
  if (offset >= text.size()) return 0;
  std::size_t length = 0;
  return decode(text, offset, length);
}

std::size_t text_cells(std::string_view text) {
  std::size_t cells = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    std::size_t length = 0;
    cells += static_cast<std::size_t>(decode(text, offset, length));
    offset += length;
  }
  return cells;
}

std::string truncate_to_cells(std::string_view text, std::size_t cells) {
  std::size_t used = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    std::size_t length = 0;
    const int width = decode(text, offset, length);
    if (used + static_cast<std::size_t>(width) > cells) break;
    used += static_cast<std::size_t>(width);
    offset += length;
  }
  return std::string{text.substr(0, offset)};
}

std::string fit_to_cells(std::string_view text, std::size_t cells, bool align_right) {
  const std::size_t used = text_cells(text);
  std::string out;
  if (used > cells) {
    // Truncating with an ellipsis keeps the fact that content is missing.
    if (cells <= 1) return std::string(cells, '.');
    out = truncate_to_cells(text, cells - 1) + "~";
    // A two-cell glyph does not fit in the room the ellipsis leaves, so the
    // truncated prefix can be one cell short: `界界` in two cells used to come
    // back as a single `~`, which pushed every later column one cell left. The
    // column boundary has to be exact whatever the content did.
    const std::size_t produced = text_cells(out);
    if (produced < cells) out += std::string(cells - produced, ' ');
    return out;
  }
  out = std::string{text};
  if (align_right) {
    out = std::string(cells - used, ' ') + out;
  } else {
    out += std::string(cells - used, ' ');
  }
  return out;
}

ColumnPlan plan_columns(const std::vector<std::size_t>& natural_widths,
                        std::size_t available_cells, std::size_t selected) {
  ColumnPlan plan;
  if (natural_widths.empty() || available_cells == 0) return plan;

  // Where the window starts: the selected column, pulled back so that the whole
  // row context around it is visible when there is room.
  std::size_t first = 0;
  if (selected >= natural_widths.size()) selected = natural_widths.size() - 1;
  // Centre the selection when the columns to the right are hidden.
  first = selected;

  // Give the selected column at least the minimum width so that it can be shown
  // even when it is the widest in the table.
  std::vector<std::size_t> widths = natural_widths;
  for (std::size_t& width : widths) {
    if (width < kMinCells) width = kMinCells;
  }
  widths[selected] = std::max(widths[selected], kMinCells);

  // Walk backwards from the selection to fill the room to its left, then forwards
  // to its right; both directions are trimmed if the total exceeds the space.
  // The selected column occupies space too, even when it is the first one.
  std::size_t used = widths[selected] + kSeparatorCells;
  std::size_t last = selected;
  while (first > 0) {
    const std::size_t cost = widths[first - 1] + kSeparatorCells;
    if (used + cost > available_cells) break;
    used += cost;
    --first;
  }
  while (last + 1 < natural_widths.size()) {
    const std::size_t cost = widths[last + 1] + kSeparatorCells;
    if (used + cost > available_cells) break;
    used += cost;
    ++last;
  }

  // Shrink the widest columns until the window fits. The selected column is
  // shrunk last so it stays legible.
  auto shrink = [&](std::size_t column) {
    if (widths[column] > kMinCells) {
      --widths[column];
      return true;
    }
    return false;
  };
  bool changed = true;
  while (used > available_cells && changed) {
    changed = false;
    for (std::size_t column = last + 1; column-- > first;) {
      if (column == selected) continue;
      if (shrink(column)) {
        used -= 1;
        changed = true;
      }
    }
  }
  while (used > available_cells && widths[selected] > kMinCells) {
    --widths[selected];
    --used;
  }

  plan.first_column = first;
  for (std::size_t column = first; column <= last; ++column) {
    plan.widths.push_back(widths[column]);
  }
  plan.hidden_columns = natural_widths.size() - plan.widths.size();
  return plan;
}

}  // namespace dbexplorer::ui::table_layout
