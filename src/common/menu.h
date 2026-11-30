#pragma once

// The in-game UI: a gear button in the top-right corner opens the settings panel (graphics,
// the FPS meter and its watermark, the GPU driver, and the port's credits); the FPS meter
// itself is drawn here too. Registered as app::kGame.ui, so it runs inside the renderer's
// ImGui frame with the fps the renderer measured.
namespace game {

void MenuUi(double fps);

// whether the settings panel is on screen right now; the host's
// frame pacing reads it to present at the display's own rate
// while the panel is open (section 258)
bool PanelOpen();

}  // namespace game
