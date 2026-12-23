#pragma once

#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

namespace dbexplorer::ui {

// The offscreen renderer seam.
//
// A frame is only real once FTXUI has laid it out and drawn it. This draws an
// element tree into a fixed-size buffer with FTXUI's own rasterizer
// (`Screen::Create(Dimension::Fixed(w), Dimension::Fixed(h))`, `ftxui::Render`,
// `Screen::ToString`) and returns the text, so a test can assert on what a user
// would see instead of on a snapshot of the state behind it.
//
// The same call the screen loop makes is what this performs; nothing here
// re-implements layout or clipping.
namespace frame_renderer {

// Draws `element` into a `width`x`height` buffer. Non-positive dimensions are
// raised to 1x1: FTXUI cannot draw into an empty buffer, and a frame at a
// nonsense size is a bug the caller should see rather than a crash.
[[nodiscard]] std::string render(const ftxui::Element& element, int width, int height);

// `render` split into terminal rows: exactly `height` lines, each of them the
// row of the frame, with the trailing carriage return FTXUI writes removed.
[[nodiscard]] std::vector<std::string> render_lines(const ftxui::Element& element, int width,
                                                    int height);

}  // namespace frame_renderer
}  // namespace dbexplorer::ui
