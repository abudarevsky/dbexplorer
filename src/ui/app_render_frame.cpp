// The frame composition and its offscreen draw.
//
// `render_frame()` is the tree `run()` hands to the screen, and
// `render_frame_text()` is that tree drawn into a fixed-size buffer by FTXUI
// itself. Keeping the composition in one place is what lets a test assert on the
// frame a user would see instead of on the state behind it.
#include "dbexplorer/ui/app.hpp"

#include <string>
#include <utility>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "app_internal.hpp"
#include "dbexplorer/ui/frame_renderer.hpp"

namespace dbexplorer::ui {

Element App::render_frame() const {
  // The help screen takes over the whole frame so that it is never clipped.
  if (overlay_ == Overlay::Help) return render_help();

  Elements body;
  if (view_ == View::Editor) {
    body.push_back(render_editor());
  } else if (view_ == View::Schema) {
    body.push_back(render_schema());
  } else if (view_ == View::DatabaseInfo) {
    body.push_back(render_database_info());
  } else {
    body.push_back(ftxui::hbox({render_sidebar(), ftxui::separator(), render_browser()}) |
                  ftxui::flex);
  }
  if (overlay_ == Overlay::Filter) body.push_back(render_filter_prompt());
  if (overlay_ == Overlay::Prompt) body.push_back(render_prompt());

  Elements frame = std::move(body);
  frame.push_back(render_status_bar());
  Element content = ftxui::vbox(std::move(frame));

  // Overlays are drawn on top of the frame.
  if (overlay_ == Overlay::History) return ftxui::dbox({content, render_history_overlay()});
  if (overlay_ == Overlay::Confirm) return ftxui::dbox({content, render_confirm()});
  if (overlay_ == Overlay::Export) return ftxui::dbox({content, render_export_menu()});
  if (overlay_ == Overlay::Inspect) return ftxui::dbox({content, render_inspector()});
  return content;
}

std::string App::render_frame_text(int width, int height) {
  set_terminal_size(width, height);
  const RenderQueryProbe::Guard guard{render_probe_};
  return frame_renderer::render(render_frame(), width, height);
}

}  // namespace dbexplorer::ui
