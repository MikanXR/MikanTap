#include "TapWindow.h"

#include "GlCommon.h"
#include "TapPanels.h"
#include "TapTheme.h"

#include <imgui.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl2.h>

#include <SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// MikanTap's window on Linux: an SDL2 window drawn with OpenGL.

namespace mikantap::app
{
namespace
{
constexpr int k_windowWidth= 720;
constexpr int k_windowHeight= 820;
constexpr float k_smallestScale= 0.5f;
constexpr float k_largestScale= 4.0f;

// The captured picture, as a texture ImGui can draw
class PreviewTexture : public PreviewSurface
{
public:
	void update(const std::vector<uint8_t>& pixels, int width, int height) override
	{
		if (width <= 0 || height <= 0 || pixels.size() < size_t(width) * size_t(height) * 4)
		{
			return;
		}

		if (width != m_width || height != m_height)
		{
			clear();
			glGenTextures(1, &m_name);
			glBindTexture(GL_TEXTURE_2D, m_name);
			glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			m_width= width;
			m_height= height;
		}

		// The first row given is the first row of the texture, which ImGui draws
		// at the top
		glBindTexture(GL_TEXTURE_2D, m_name);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	void clear() override
	{
		if (m_name != 0)
		{
			glDeleteTextures(1, &m_name);
		}

		m_name= 0;
		m_width= 0;
		m_height= 0;
	}

	ImTextureID getTextureId() const override { return ImTextureID(m_name); }
	int getWidth() const override { return m_width; }
	int getHeight() const override { return m_height; }

private:
	GLuint m_name= 0;
	int m_width= 0;
	int m_height= 0;
};

// The window's OpenGL context, which a session has the window let go of
class SdlContext : public WindowContext
{
public:
	SdlContext(SDL_Window* window, SDL_GLContext context)
		: m_window(window)
		, m_context(context)
	{
	}

	void release() override { SDL_GL_MakeCurrent(m_window, nullptr); }
	void take() override { SDL_GL_MakeCurrent(m_window, m_context); }

private:
	SDL_Window* m_window;
	SDL_GLContext m_context;
};

// The scale the window is drawn at. X11 gives no figure that can be relied
// on, so it is 1 unless MIKANTAP_SCALE says otherwise.
float readScale()
{
	const char* text= std::getenv("MIKANTAP_SCALE");
	const float scale= text != nullptr ? float(std::atof(text)) : 1.0f;

	return scale >= k_smallestScale && scale <= k_largestScale ? scale : 1.0f;
}

int failToOpen(const char* what)
{
	std::fprintf(stderr, "MikanTap's window could not be opened: %s: %s\n", what, SDL_GetError());
	std::fprintf(stderr, "MikanTap --headless runs with no window. MikanTap --help lists its options.\n");
	return 1;
}

int runWindowLoop()
{
	// The window's context is a GLX one and a session's is an EGL one, each on a
	// thread of its own. A driver that rewrites the OpenGL entry points for the
	// one refuses the other for as long as the first is in use, and the session
	// would then draw nothing. Asked before the first OpenGL call, the entry
	// points are left as they are and both work.
	setenv("__GLVND_DISALLOW_PATCHING", "1", 1);

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0)
	{
		return failToOpen("SDL has no display");
	}

	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
	SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);

	const float scale= readScale();
	SDL_Window* window=
		SDL_CreateWindow("MikanTap", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, int(k_windowWidth * scale),
						 int(k_windowHeight * scale), SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);

	if (window == nullptr)
	{
		const int result= failToOpen("no window");

		SDL_Quit();
		return result;
	}

	SDL_GLContext context= SDL_GL_CreateContext(window);

	if (context == nullptr)
	{
		const int result= failToOpen("no OpenGL 4.2 context");

		SDL_DestroyWindow(window);
		SDL_Quit();
		return result;
	}

	SDL_GL_MakeCurrent(window, context);
	SDL_GL_SetSwapInterval(1);

	PreviewTexture preview;
	SdlContext windowContext(window, context);
	TapPanels panels(preview, &windowContext);

	// ImGui keeps a pointer to the file name, which lives as long as the panels.
	const std::string& iniPath= panels.getLayoutPath();

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io= ImGui::GetIO();
	io.IniFilename= iniPath.empty() ? nullptr : iniPath.c_str();
	io.ConfigFlags|= ImGuiConfigFlags_NavEnableKeyboard;
	// Both are set before the first frame, which is when the saved layout and
	// the pulled-out panels' windows are read back
	io.ConfigFlags|= ImGuiConfigFlags_DockingEnable;

	// A panel pulled out becomes a window of its own only under X11, where a
	// program may place its windows. Elsewhere it floats inside the main window.
	const char* videoDriver= SDL_GetCurrentVideoDriver();

	if (videoDriver != nullptr && std::strcmp(videoDriver, "x11") == 0)
	{
		io.ConfigFlags|= ImGuiConfigFlags_ViewportsEnable;
	}

	// A drag that starts on the picture moves nothing
	io.ConfigWindowsMoveFromTitleBarOnly= true;

	applyTapStyle();
	loadTapFont();
	ImGui::GetStyle().ScaleAllSizes(scale);
	ImGui::GetStyle().FontScaleDpi= scale;

	ImGui_ImplSDL2_InitForOpenGL(window, context);
	ImGui_ImplOpenGL3_Init("#version 420");

	bool isDone= false;

	while (!isDone)
	{
		SDL_Event event;

		while (SDL_PollEvent(&event))
		{
			ImGui_ImplSDL2_ProcessEvent(&event);

			isDone= isDone || event.type == SDL_QUIT
					|| (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE
						&& event.window.windowID == SDL_GetWindowID(window));
		}

		if (isDone)
		{
			break;
		}

		if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0)
		{
			SDL_Delay(10);
			continue;
		}

		ImGui_ImplOpenGL3_NewFrame();
		ImGui_ImplSDL2_NewFrame();
		ImGui::NewFrame();

		panels.draw();

		ImGui::Render();

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, int(io.DisplaySize.x * io.DisplayFramebufferScale.x),
				   int(io.DisplaySize.y * io.DisplayFramebufferScale.y));
		glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

		// The panels pulled out of the main window, each an OS window of its own.
		// Drawing them leaves another window's context current.
		if ((io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0)
		{
			ImGui::UpdatePlatformWindows();
			ImGui::RenderPlatformWindowsDefault();
			SDL_GL_MakeCurrent(window, context);
		}

		SDL_GL_SwapWindow(window);
	}

	panels.close();

	ImGui_ImplOpenGL3_Shutdown();
	ImGui_ImplSDL2_Shutdown();
	ImGui::DestroyContext();

	SDL_GL_DeleteContext(context);
	SDL_DestroyWindow(window);
	SDL_Quit();
	return 0;
}
} // namespace

int runTapWindow() { return runWindowLoop(); }
} // namespace mikantap::app
