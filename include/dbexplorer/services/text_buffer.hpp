#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace dbexplorer::services {

// A small editable text buffer with a UTF-8 aware cursor.
//
// Every editable field in the UI (SQL editor, filter prompt, text prompts) owns
// exactly one instance, so a keystroke can only ever reach the field that is
// focused. The cursor is always positioned on a UTF-8 character boundary, which
// is why moving, deleting and rendering multibyte text stays consistent.
class TextBuffer {
 public:
  TextBuffer() = default;

  void set(std::string text);
  [[nodiscard]] const std::string& text() const noexcept { return text_; }
  [[nodiscard]] std::size_t size() const noexcept { return text_.size(); }
  [[nodiscard]] bool empty() const noexcept { return text_.empty(); }

  // Cursor position, always on a character boundary.
  [[nodiscard]] std::size_t cursor() const noexcept { return cursor_; }
  void set_cursor(std::size_t position);

  // Character coordinates of the cursor inside the current line.
  [[nodiscard]] std::size_t line() const noexcept;
  [[nodiscard]] std::size_t column() const noexcept;
  [[nodiscard]] std::size_t line_count() const noexcept;

  // Editing. Each of them moves the cursor accordingly.
  void insert(std::string_view text);
  // Deletes the character before the cursor; a no-op at the start.
  void erase_backward();
  // Deletes the character at the cursor; a no-op at the end.
  void erase_forward();

  // Cursor movement, one character or one line at a time.
  void move_left();
  void move_right();
  void move_home();
  void move_end();
  // Moves by whole lines, keeping the character column (clamped to the line).
  void move_line(int delta);

 private:
  // Largest byte offset <= `position` that starts a UTF-8 character.
  [[nodiscard]] std::size_t clamp_to_boundary(std::size_t position) const noexcept;

  std::string text_;
  std::size_t cursor_ = 0;
};

}  // namespace dbexplorer::services
