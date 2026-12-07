#pragma once

// The look MikanTap shares with the MikanXR editor: its colors, its metrics
// and its font.

namespace mikantap::app
{
// Sets the colors and the metrics, as authored for a scale of 1. Call it before
// the style is scaled for the monitor.
void applyTapStyle();

// Adds the font compiled into the executable as the default font. False, with
// ImGui's own font left in place, when the executable carries none.
bool loadTapFont();
} // namespace mikantap::app
