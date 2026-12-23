#include "dbexplorer/ui/frame_renderer.hpp"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

namespace dbexplorer::ui {
namespace frame_renderer {
namespace {

ftxui::Screen make_screen(int width, int height) {
  const int w = width > 0 ? width : 1;
  const int h = height > 0 ? height : 1;
  return ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
}

}  // namespace

std::string render(const ftxui::Element& element, int width, int height) {
  ftxui::Screen screen = make_screen(width, height);
  // FTXUI's own draw: it measures, resolves the layout to the buffer's box and
  // rasterizes the tree into the screen. Doing it by hand would produce a frame
  // that only this test sees.
  ftxui::Render(screen, element);
  return screen.ToString();
}

std::vector<std::string> render_lines(const ftxui::Element& element, int width, int height) {
  const std::string frame = render(element, width, height);
  std::vector<std::string> lines;
  std::string line;
  for (const char c : frame) {
    if (c == '\n') {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines.push_back(line);
      line.clear();
      continue;
    }
    line += c;
  }
  if (!line.empty()) {
    if (line.back() == '\r') line.pop_back();
    lines.push_back(line);
  }
  return lines;
}

}  // namespace frame_renderer
}  // namespace dbexplorer::ui
