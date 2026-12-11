#pragma once

#include <imgui.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// What MikanTap's window shows, which is the same on every system. The window
// itself, and the texture the captured picture is drawn from, are each
// system's own: TapWindowWin32.cpp, TapWindowSdl.cpp and TapWindowMac.mm.

namespace mikantap::app
{
// The captured picture, as a texture ImGui can draw
class PreviewSurface
{
public:
	virtual ~PreviewSurface()= default;

	// Takes a picture of RGBA bytes, its rows top first
	virtual void update(const std::vector<uint8_t>& pixels, int width, int height)= 0;
	virtual void clear()= 0;
	// Zero while there is no picture
	virtual ImTextureID getTextureId() const= 0;
	virtual int getWidth() const= 0;
	virtual int getHeight() const= 0;
};

// The graphics context the window's thread holds, where the window has one of
// that kind. A session opens and closes its own graphics on the window's
// thread, and under OpenGL a thread holds one context at a time, so the window
// lets go of its own for that long.
class WindowContext
{
public:
	virtual ~WindowContext()= default;

	virtual void release()= 0;
	virtual void take()= 0;
};

class TapPanels
{
public:
	// Reads the settings. The preview and the context outlive the panels. A
	// window with no context to let go of gives none.
	explicit TapPanels(PreviewSurface& preview, WindowContext* context= nullptr);
	~TapPanels();

	// The file ImGui keeps the layout in. Empty where there is no settings
	// folder. ImGui keeps a pointer to it, so it lives as long as the panels.
	const std::string& getLayoutPath() const;

	// Draws the menu bar and the three panels, inside an ImGui frame
	void draw();

	// Ends the session, saves the settings and lets go of the picture. Call it
	// before the window's graphics are closed.
	void close();

private:
	struct State;
	std::unique_ptr<State> m_state;
};
} // namespace mikantap::app
