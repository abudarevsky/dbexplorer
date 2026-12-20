#include "dbexplorer/services/text_buffer.hpp"

#include <algorithm>
#include <vector>

namespace dbexplorer::services {

namespace {

// True for UTF-8 continuation bytes (0b10xxxxxx).
bool is_continuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

// Byte offset of the newline that starts the line containing `position`, or
// `npos` when the position is on the first line.
std::size_t previous_newline_of(std::string_view text, std::size_t position) {
  if (position == 0) return std::string::npos;
  const std::size_t limit = std::min(position, text.size()) - 1;
  return text.rfind('\n', limit);
}

// Byte length of the UTF-8 character starting at `start`.
std::size_t character_length(std::string_view text, std::size_t start) {
  if (start >= text.size()) return 0;
  const unsigned char lead = static_cast<unsigned char>(text[start]);
  std::size_t length = 1;
  if ((lead & 0xE0) == 0xC0) length = 2;
  else if ((lead & 0xF0) == 0xE0) length = 3;
  else if ((lead & 0xF8) == 0xF0) length = 4;
  if (start + length > text.size()) return 1;  // truncated input: never split
  return length;
}

}  // namespace

std::size_t TextBuffer::clamp_to_boundary(std::size_t position) const noexcept {
  std::size_t clamped = std::min(position, text_.size());
  while (clamped > 0 && clamped < text_.size() && is_continuation(text_[clamped])) --clamped;
  return clamped;
}

void TextBuffer::set(std::string text) {
  text_ = std::move(text);
  cursor_ = text_.size();
}

void TextBuffer::set_cursor(std::size_t position) {
  cursor_ = clamp_to_boundary(position);
}

std::size_t TextBuffer::line() const noexcept {
  std::size_t lines = 0;
  for (std::size_t i = 0; i < cursor_; ++i) {
    if (text_[i] == '\n') ++lines;
  }
  return lines;
}

std::size_t TextBuffer::column() const noexcept {
  const std::size_t line_start = previous_newline_of(text_, cursor_);
  const std::size_t from = line_start == std::string::npos ? 0 : line_start + 1;
  std::size_t columns = 0;
  for (std::size_t i = from; i < cursor_;) {
    i += character_length(text_, i);
    ++columns;
  }
  return columns;
}

std::size_t TextBuffer::line_count() const noexcept {
  std::size_t lines = 1;
  for (const char c : text_) {
    if (c == '\n') ++lines;
  }
  return lines;
}

void TextBuffer::insert(std::string_view text) {
  cursor_ = clamp_to_boundary(cursor_);
  text_.insert(cursor_, text);
  cursor_ += text.size();
}

void TextBuffer::erase_backward() {
  cursor_ = clamp_to_boundary(cursor_);
  if (cursor_ == 0) return;
  std::size_t start = cursor_ - 1;
  while (start > 0 && is_continuation(text_[start])) --start;
  text_.erase(start, cursor_ - start);
  cursor_ = start;
}

void TextBuffer::erase_forward() {
  cursor_ = clamp_to_boundary(cursor_);
  if (cursor_ >= text_.size()) return;
  const std::size_t length = character_length(text_, cursor_);
  text_.erase(cursor_, length);
}

void TextBuffer::move_left() {
  cursor_ = clamp_to_boundary(cursor_);
  if (cursor_ == 0) return;
  std::size_t start = cursor_ - 1;
  while (start > 0 && is_continuation(text_[start])) --start;
  cursor_ = start;
}

void TextBuffer::move_right() {
  cursor_ = clamp_to_boundary(cursor_);
  if (cursor_ >= text_.size()) return;
  cursor_ = std::min(text_.size(), cursor_ + character_length(text_, cursor_));
}

void TextBuffer::move_home() {
  const std::size_t line_start = previous_newline_of(text_, cursor_);
  cursor_ = line_start == std::string::npos ? 0 : line_start + 1;
}

void TextBuffer::move_end() {
  const std::size_t line_start = previous_newline_of(text_, cursor_);
  const std::size_t from = line_start == std::string::npos ? 0 : line_start + 1;
  const std::size_t newline = text_.find('\n', from);
  cursor_ = newline == std::string::npos ? text_.size() : newline;
}

void TextBuffer::move_line(int delta) {
  // Byte offset of every line start; walking line indices cannot get stuck on a
  // newline the way arithmetic on the cursor position can.
  std::vector<std::size_t> line_starts{0};
  for (std::size_t i = 0; i < text_.size(); ++i) {
    if (text_[i] == '\n') line_starts.push_back(i + 1);
  }

  const std::size_t boundary = clamp_to_boundary(cursor_);
  // Index of the line the cursor is on.
  std::size_t current = 0;
  for (std::size_t i = 0; i < line_starts.size(); ++i) {
    if (line_starts[i] <= boundary) current = i;
  }

  const long target = static_cast<long>(current) + delta;
  const long clamped = std::clamp<long>(target, 0, static_cast<long>(line_starts.size()) - 1);
  const std::size_t index = static_cast<std::size_t>(clamped);

  // Keep the character column, clamped to the length of the target line.
  std::size_t column = 0;
  for (std::size_t i = line_starts[current]; i < boundary;) {
    i += character_length(text_, i);
    ++column;
  }

  const std::size_t start = line_starts[index];
  std::size_t end_of_line = start;
  while (end_of_line < text_.size() && text_[end_of_line] != '\n') {
    end_of_line += character_length(text_, end_of_line);
  }
  std::size_t offset = start;
  for (std::size_t i = 0; i < column && offset < end_of_line; ++i) {
    offset += character_length(text_, offset);
  }
  cursor_ = offset;
}

}  // namespace dbexplorer::services
