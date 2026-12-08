#include "TapWindow.h"

#include "AppSettings.h"
#include "SpoutCapture.h"
#include "TapSession.h"
#include "TapTheme.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
// The calls that build the default layout
#include <imgui_internal.h>

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace mikantap::app
{
using Microsoft::WRL::ComPtr;

namespace
{
constexpr int k_windowWidth= 720;
constexpr int k_windowHeight= 820;
constexpr float k_checkerSize= 12.0f;

// The panels. Dear ImGui keeps the saved layout by these names.
constexpr const char* k_connectionPanel= "Connection";
constexpr const char* k_statusPanel= "Status";
constexpr const char* k_picturePanel= "Picture";
// The share of the window's height the default layout gives the Connection
// panel, and the share of what is left that it gives the Picture panel
constexpr float k_connectionHeightRatio= 0.33f;
constexpr float k_pictureHeightRatio= 0.50f;

const ImVec4 k_warningColor(1.0f, 0.4f, 0.3f, 1.0f);

//-- Direct3D 11 -----

struct Direct3D
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDXGISwapChain> swapChain;
	ComPtr<ID3D11RenderTargetView> renderTarget;
};

Direct3D g_d3d;
UINT g_resizeWidth= 0;
UINT g_resizeHeight= 0;

void createRenderTarget()
{
	ComPtr<ID3D11Texture2D> backBuffer;

	g_d3d.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
	g_d3d.device->CreateRenderTargetView(backBuffer.Get(), nullptr, &g_d3d.renderTarget);
}

bool createDirect3D(HWND window)
{
	DXGI_SWAP_CHAIN_DESC description= {};
	description.BufferCount= 2;
	description.BufferDesc.Format= DXGI_FORMAT_R8G8B8A8_UNORM;
	description.BufferUsage= DXGI_USAGE_RENDER_TARGET_OUTPUT;
	description.OutputWindow= window;
	description.SampleDesc.Count= 1;
	description.Windowed= TRUE;
	description.SwapEffect= DXGI_SWAP_EFFECT_DISCARD;

	const D3D_FEATURE_LEVEL featureLevels[]= {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};

	if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, featureLevels, 2,
											 D3D11_SDK_VERSION, &description, &g_d3d.swapChain, &g_d3d.device, nullptr,
											 &g_d3d.context)))
	{
		return false;
	}

	createRenderTarget();
	return true;
}

// The captured picture, as a texture ImGui can draw
class PreviewTexture
{
public:
	void update(const std::vector<uint8_t>& pixels, int width, int height)
	{
		if (width != m_width || height != m_height)
		{
			m_view.Reset();
			m_texture.Reset();

			D3D11_TEXTURE2D_DESC description= {};
			description.Width= UINT(width);
			description.Height= UINT(height);
			description.MipLevels= 1;
			description.ArraySize= 1;
			description.Format= DXGI_FORMAT_R8G8B8A8_UNORM;
			description.SampleDesc.Count= 1;
			description.Usage= D3D11_USAGE_DYNAMIC;
			description.BindFlags= D3D11_BIND_SHADER_RESOURCE;
			description.CPUAccessFlags= D3D11_CPU_ACCESS_WRITE;

			if (FAILED(g_d3d.device->CreateTexture2D(&description, nullptr, &m_texture))
				|| FAILED(g_d3d.device->CreateShaderResourceView(m_texture.Get(), nullptr, &m_view)))
			{
				m_width= 0;
				m_height= 0;
				return;
			}

			m_width= width;
			m_height= height;
		}

		D3D11_MAPPED_SUBRESOURCE mapped= {};

		if (FAILED(g_d3d.context->Map(m_texture.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
		{
			return;
		}

		for (int row= 0; row < height; row++)
		{
			std::memcpy(static_cast<uint8_t*>(mapped.pData) + size_t(row) * mapped.RowPitch,
						pixels.data() + size_t(row) * size_t(width) * 4, size_t(width) * 4);
		}

		g_d3d.context->Unmap(m_texture.Get(), 0);
	}

	void clear()
	{
		m_view.Reset();
		m_texture.Reset();
		m_width= 0;
		m_height= 0;
	}

	// Draws the picture over a checkerboard, so its transparent parts show as such
	void draw() const
	{
		if (m_view == nullptr)
		{
			ImGui::TextDisabled("No picture yet.");
			return;
		}

		// As large as the panel allows at the picture's own shape, enlarged when
		// the panel is the larger of the two, and centered in the room left over
		const ImVec2 room= ImGui::GetContentRegionAvail();

		if (room.x < 1.0f || room.y < 1.0f)
		{
			return;
		}

		const float scale= std::min(room.x / float(m_width), room.y / float(m_height));
		const ImVec2 size(float(m_width) * scale, float(m_height) * scale);
		const ImVec2 cursor= ImGui::GetCursorScreenPos();
		const ImVec2 origin(cursor.x + (room.x - size.x) * 0.5f, cursor.y + (room.y - size.y) * 0.5f);
		ImDrawList* drawList= ImGui::GetWindowDrawList();

		ImGui::SetCursorScreenPos(origin);

		for (float y= 0.0f; y < size.y; y+= k_checkerSize)
		{
			for (float x= 0.0f; x < size.x; x+= k_checkerSize)
			{
				const bool isLight= (int(x / k_checkerSize) + int(y / k_checkerSize)) % 2 == 0;
				const ImVec2 corner(origin.x + x, origin.y + y);
				const ImVec2 farCorner(origin.x + std::min(x + k_checkerSize, size.x),
									   origin.y + std::min(y + k_checkerSize, size.y));

				drawList->AddRectFilled(corner, farCorner,
										isLight ? IM_COL32(110, 110, 110, 255) : IM_COL32(70, 70, 70, 255));
			}
		}

		ImGui::Image(ImTextureRef(ImTextureID(m_view.Get())), size);
	}

private:
	ComPtr<ID3D11Texture2D> m_texture;
	ComPtr<ID3D11ShaderResourceView> m_view;
	int m_width= 0;
	int m_height= 0;
};

LRESULT WINAPI handleWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam))
	{
		return TRUE;
	}

	switch (message)
	{
	case WM_SIZE:
		if (wParam != SIZE_MINIMIZED)
		{
			g_resizeWidth= UINT(LOWORD(lParam));
			g_resizeHeight= UINT(HIWORD(lParam));
		}
		return 0;
	case WM_SYSCOMMAND:
		// No Alt menu
		if ((wParam & 0xfff0) == SC_KEYMENU)
		{
			return 0;
		}
		break;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}

	return DefWindowProcW(window, message, wParam, lParam);
}

//-- The window's contents -----

// A text field over a std::string
bool inputText(const char* label, std::string& text, ImGuiInputTextFlags flags= 0)
{
	char buffer[512]= {};
	text.copy(buffer, sizeof(buffer) - 1);

	if (!ImGui::InputText(label, buffer, sizeof(buffer), flags))
	{
		return false;
	}

	text= buffer;
	return true;
}

std::string trim(const std::string& text)
{
	const size_t first= text.find_first_not_of(" \t");
	const size_t last= text.find_last_not_of(" \t");

	return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
}

struct WindowState
{
	std::string settingsFolder;
	AppSettings settings;
	std::string lobbyCode;
	std::vector<std::string> senderNames;
	std::unique_ptr<TapSession> session;
	PreviewTexture preview;
	uint64_t previewSerial= 0;
	std::vector<uint8_t> previewPixels;
};

void refreshSenders(WindowState& state)
{
	state.senderNames= SpoutCapture::listSenders();

	// The last sender stays on offer, running or not.
	if (!state.settings.lastSender.empty()
		&& std::find(state.senderNames.begin(), state.senderNames.end(), state.settings.lastSender)
			   == state.senderNames.end())
	{
		state.senderNames.insert(state.senderNames.begin(), state.settings.lastSender);
	}

	if (state.settings.lastSender.empty() && !state.senderNames.empty())
	{
		state.settings.lastSender= state.senderNames.front();
	}
}

void drawSettings(WindowState& state)
{
	const bool isRunning= state.session != nullptr;

	// The fields take the panel's width less the room their labels need, and the
	// sender's less the button beside it, so a narrow panel clips none of them
	const ImGuiStyle& style= ImGui::GetStyle();
	const float labelWidth= ImGui::CalcTextSize("Spout sender").x + style.ItemInnerSpacing.x;
	const float refreshWidth= ImGui::CalcTextSize("Refresh").x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;

	ImGui::BeginDisabled(isRunning);
	ImGui::PushItemWidth(-labelWidth);

	inputText("Relay", state.settings.relayUrl);
	inputText("Your name", state.settings.displayName);
	inputText("Lobby code", state.lobbyCode, ImGuiInputTextFlags_CharsUppercase);

	// What is sent: a Spout sender's picture, or a Mikan client on this
	// machine, which finds MikanTap where it would find an editor
	const char* const sources[]= {"A Spout sender", "A Mikan client"};
	int source= state.settings.isClientMode ? 1 : 0;

	if (ImGui::Combo("Send", &source, sources, 2))
	{
		state.settings.isClientMode= source == 1;
	}

	ImGui::PopItemWidth();

	if (state.settings.isClientMode)
	{
		ImGui::TextWrapped("Start the Mikan client after you connect. It connects to MikanTap as it would to an "
						   "editor on this PC, and its color, depth and shadow are sent.");
		ImGui::EndDisabled();
		return;
	}

	ImGui::SetNextItemWidth(-(labelWidth + refreshWidth));

	if (ImGui::BeginCombo("Spout sender", state.settings.lastSender.c_str()))
	{
		for (const std::string& name : state.senderNames)
		{
			if (ImGui::Selectable(name.c_str(), name == state.settings.lastSender))
			{
				state.settings.lastSender= name;
			}
		}

		ImGui::EndCombo();
	}

	ImGui::SameLine();

	if (ImGui::Button("Refresh"))
	{
		refreshSenders(state);
	}

	ImGui::EndDisabled();
}

void drawConnectButton(WindowState& state)
{
	if (state.session == nullptr)
	{
		const std::string code= trim(state.lobbyCode);
		const bool canConnect= !code.empty() && !state.settings.relayUrl.empty()
							   && (state.settings.isClientMode || !state.settings.lastSender.empty());

		ImGui::BeginDisabled(!canConnect);

		if (ImGui::Button("Connect"))
		{
			// The code is kept with the rest, for the next run to offer.
			state.settings.lastLobbyCode= code;
			saveAppSettings(state.settingsFolder, state.settings);

			TapSessionSettings settings;
			settings.relayUrl= trim(state.settings.relayUrl);
			settings.lobbyCode= code;
			settings.displayName= trim(state.settings.displayName);
			settings.senderName= state.settings.lastSender;
			settings.mode= state.settings.isClientMode ? TapMode::mikanClient : TapMode::spoutSender;

			if (settings.displayName.empty())
			{
				settings.displayName= getComputerName();
			}

			state.session= std::make_unique<TapSession>(settings);
			state.preview.clear();
			state.previewSerial= 0;
		}

		ImGui::EndDisabled();
		return;
	}

	if (ImGui::Button("Disconnect"))
	{
		// Waits up to a second for the editor to answer the goodbye.
		state.session->stop();
		state.session.reset();
	}
}

// A group of name and value rows, under a heading
bool beginRows(const char* heading)
{
	ImGui::SeparatorText(heading);

	if (!ImGui::BeginTable(heading, 2, ImGuiTableFlags_SizingFixedFit))
	{
		return false;
	}

	// The widest name any group shows, so the values of every group line up
	ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Pictures read").x);
	ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
	return true;
}

// The session's words for a state start in lower case, as its console line
// wants them. A row's value starts with a capital.
std::string capitalize(std::string text)
{
	if (!text.empty() && text[0] >= 'a' && text[0] <= 'z')
	{
		text[0]= char(text[0] - 'a' + 'A');
	}

	return text;
}

// One row. The value wraps at the panel's edge, and is drawn in the warning
// color when it says something is wrong.
void drawRow(const char* name, const std::string& value, bool isWarning= false)
{
	ImGui::TableNextRow();
	ImGui::TableNextColumn();
	ImGui::TextDisabled("%s", name);
	ImGui::TableNextColumn();

	if (isWarning)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, k_warningColor);
	}

	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(value.c_str());
	ImGui::PopTextWrapPos();

	if (isWarning)
	{
		ImGui::PopStyleColor();
	}
}

std::string formatText(const char* format, ...)
{
	char buffer[256]= {};
	va_list arguments;

	va_start(arguments, format);
	std::vsnprintf(buffer, sizeof(buffer), format, arguments);
	va_end(arguments);
	return buffer;
}

void drawStatus(const TapSessionSnapshot& snapshot)
{
	if (beginRows("Link"))
	{
		if (snapshot.linkState == LinkState::connected)
		{
			drawRow("State", "Connected");
			drawRow("Path", snapshot.isRelayed ? "Through the relay" : "Direct");
			drawRow("Bitrate", formatText("%d of %d kbps", snapshot.actualKbps, snapshot.targetKbps));

			if (snapshot.isAtFloor)
			{
				drawRow("", "The link is too slow: the picture is at the lowest rate it can be sent at.", true);
			}

			drawRow("Round trip", formatText("%.0f ms", snapshot.roundTripMs));
		}
		else if (snapshot.linkState == LinkState::ended && !snapshot.isWaitingForEditor)
		{
			drawRow("State", "Ended: " + snapshot.endReason, true);
		}
		else
		{
			drawRow("State", capitalize(describeLink(snapshot)));

			if (snapshot.isWaitingForEditor)
			{
				drawRow("", "The editor has not opened this invitation yet. This keeps trying until it has.");
			}
		}

		ImGui::EndTable();
	}

	if (beginRows("Encoder"))
	{
		if (!snapshot.encoderError.empty())
		{
			drawRow("Encoder", snapshot.encoderError, true);
		}
		else
		{
			drawRow("Encoder", snapshot.encoderDescription.empty() ? "Not open yet" : snapshot.encoderDescription);
		}

		// Where the frame that is sent is put together, and why not on the card
		if (snapshot.isAtlasOnGpu)
		{
			drawRow("Frame", "Built on the graphics card");
		}
		else
		{
			drawRow("Frame",
					snapshot.gpuNote.empty() ? std::string("Built in memory") : "Built in memory: " + snapshot.gpuNote,
					!snapshot.gpuNote.empty());
		}

		if (snapshot.pictureWidth > 0)
		{
			drawRow("Picture", formatText("%dx%d", snapshot.pictureWidth, snapshot.pictureHeight));
		}

		ImGui::EndTable();
	}

	if (snapshot.mode == TapMode::mikanClient && beginRows("Client"))
	{
		drawRow("Client", capitalize(describeClient(snapshot.client).c_str()), !snapshot.client.listenError.empty());

		if (snapshot.client.target.isSet())
		{
			drawRow("Buffers", std::string("Color") + (snapshot.client.target.hasDepth ? ", depth" : "")
								   + (snapshot.client.target.hasShadow ? ", shadow" : ""));
		}

		ImGui::EndTable();
	}

	if (beginRows("Capture"))
	{
		drawRow("Sender", snapshot.capture.senderName);
		drawRow("State", capitalize(describeCaptureState(snapshot.capture.state)));

		if (snapshot.capture.width > 0)
		{
			drawRow("Size", formatText("%dx%d", snapshot.capture.width, snapshot.capture.height));
			drawRow("Format", formatText("%d", snapshot.capture.textureFormat));
			drawRow("Pictures read", formatText("%llu", (unsigned long long)snapshot.capture.picturesCaptured));
		}

		ImGui::EndTable();
	}
}

// Docks the three panels as a stack: Connection, Status under it, and Picture
// at the bottom. Windows docked anywhere else, or pulled out, come back.
void buildDefaultLayout(ImGuiID dockspaceId, const ImVec2& size)
{
	ImGui::DockBuilderRemoveNode(dockspaceId);
	ImGui::DockBuilderAddNode(dockspaceId, ImGuiDockNodeFlags_DockSpace);
	ImGui::DockBuilderSetNodeSize(dockspaceId, size);

	// Status takes the node that is left, which is the one that grows into the
	// room a panel leaves: the Picture panel's, once it is pulled out
	ImGuiID statusId= dockspaceId;
	const ImGuiID connectionId=
		ImGui::DockBuilderSplitNode(statusId, ImGuiDir_Up, k_connectionHeightRatio, nullptr, &statusId);
	const ImGuiID pictureId=
		ImGui::DockBuilderSplitNode(statusId, ImGuiDir_Down, k_pictureHeightRatio, nullptr, &statusId);

	ImGui::DockBuilderDockWindow(k_connectionPanel, connectionId);
	ImGui::DockBuilderDockWindow(k_statusPanel, statusId);
	ImGui::DockBuilderDockWindow(k_picturePanel, pictureId);
	ImGui::DockBuilderFinish(dockspaceId);
}

void drawWindow(WindowState& state)
{
	bool isLayoutReset= false;

	if (ImGui::BeginMainMenuBar())
	{
		if (ImGui::BeginMenu("View"))
		{
			isLayoutReset= ImGui::MenuItem("Reset layout");
			ImGui::EndMenu();
		}

		// The version at the right end, where a person can read it out
		const char* version= "MikanTap " MIKANTAP_VERSION;

		ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::CalcTextSize(version).x - ImGui::GetStyle().ItemSpacing.x);
		ImGui::TextDisabled("%s", version);

		ImGui::EndMainMenuBar();
	}

	// The panels dock into the whole of the main window. The first run, which
	// has no saved layout, gets the default one.
	const ImGuiViewport* viewport= ImGui::GetMainViewport();
	const ImGuiID dockspaceId= ImGui::GetID("MikanTapDockspace");

	if (isLayoutReset || ImGui::DockBuilderGetNode(dockspaceId) == nullptr)
	{
		buildDefaultLayout(dockspaceId, viewport->WorkSize);
	}

	ImGui::DockSpaceOverViewport(dockspaceId, viewport);

	// No panel has a close button, so none can be lost
	if (ImGui::Begin(k_connectionPanel, nullptr, ImGuiWindowFlags_NoCollapse))
	{
		drawSettings(state);
		drawConnectButton(state);
	}

	ImGui::End();

	if (ImGui::Begin(k_statusPanel, nullptr, ImGuiWindowFlags_NoCollapse))
	{
		if (state.session != nullptr)
		{
			drawStatus(state.session->getSnapshot());
		}
		else
		{
			ImGui::TextDisabled("Not connected.");
		}
	}

	ImGui::End();

	// A picture nobody can see, in a tab behind another, is not copied
	if (ImGui::Begin(k_picturePanel, nullptr,
					 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
	{
		if (state.session != nullptr)
		{
			int width= 0;
			int height= 0;

			if (state.session->getPreview(state.previewSerial, state.previewPixels, width, height))
			{
				state.preview.update(state.previewPixels, width, height);
			}

			state.preview.draw();
		}
		else
		{
			ImGui::TextDisabled("Not connected.");
		}
	}

	ImGui::End();
}

int runWindowLoop()
{
	// Started from Explorer, the console this program has is its own, and of
	// no use. Started from a console, it is that console, and stays.
	DWORD consoleProcesses[2];
	if (GetConsoleProcessList(consoleProcesses, 2) == 1)
	{
		FreeConsole();
	}

	ImGui_ImplWin32_EnableDpiAwareness();
	const float scale= ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));

	WNDCLASSEXW windowClass= {sizeof(windowClass)};
	windowClass.style= CS_CLASSDC;
	windowClass.lpfnWndProc= handleWindowMessage;
	windowClass.hInstance= GetModuleHandleW(nullptr);
	// The icon the resource script compiles in, at the two sizes a window shows:
	// the large one for the task switcher and the small one for the title bar.
	windowClass.hIcon=
		static_cast<HICON>(LoadImageW(windowClass.hInstance, L"MIKANTAP_ICON", IMAGE_ICON, GetSystemMetrics(SM_CXICON),
									  GetSystemMetrics(SM_CYICON), LR_SHARED));
	windowClass.hIconSm=
		static_cast<HICON>(LoadImageW(windowClass.hInstance, L"MIKANTAP_ICON", IMAGE_ICON,
									  GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
	windowClass.lpszClassName= L"MikanTap";
	RegisterClassExW(&windowClass);

	HWND window=
		CreateWindowW(windowClass.lpszClassName, L"MikanTap", WS_OVERLAPPEDWINDOW, 100, 100, int(k_windowWidth * scale),
					  int(k_windowHeight * scale), nullptr, nullptr, windowClass.hInstance, nullptr);

	if (!createDirect3D(window))
	{
		MessageBoxW(window, L"Direct3D 11 could not be opened.", L"MikanTap", MB_ICONERROR);
		DestroyWindow(window);
		UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
		return 1;
	}

	ShowWindow(window, SW_SHOWDEFAULT);
	UpdateWindow(window);

	WindowState state;
	state.settingsFolder= getSettingsFolder();
	state.settings= loadAppSettings(state.settingsFolder);
	state.lobbyCode= state.settings.lastLobbyCode;
	refreshSenders(state);

	// ImGui keeps a pointer to the file name, so it lives as long as ImGui.
	const std::string iniPath= state.settingsFolder.empty() ? std::string() : state.settingsFolder + "\\imgui.ini";

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io= ImGui::GetIO();
	io.IniFilename= iniPath.empty() ? nullptr : iniPath.c_str();
	io.ConfigFlags|= ImGuiConfigFlags_NavEnableKeyboard;
	// Both are set before the first frame, which is when the saved layout and
	// the pulled-out panels' windows are read back
	io.ConfigFlags|= ImGuiConfigFlags_DockingEnable;
	io.ConfigFlags|= ImGuiConfigFlags_ViewportsEnable;
	// A drag that starts on the picture moves nothing
	io.ConfigWindowsMoveFromTitleBarOnly= true;

	applyTapStyle();
	loadTapFont();
	ImGui::GetStyle().ScaleAllSizes(scale);
	ImGui::GetStyle().FontScaleDpi= scale;

	ImGui_ImplWin32_Init(window);
	ImGui_ImplDX11_Init(g_d3d.device.Get(), g_d3d.context.Get());

	bool isDone= false;

	while (!isDone)
	{
		MSG message;

		while (PeekMessageW(&message, nullptr, 0U, 0U, PM_REMOVE))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
			isDone= isDone || message.message == WM_QUIT;
		}

		if (isDone)
		{
			break;
		}

		if (g_resizeWidth != 0 && g_resizeHeight != 0)
		{
			g_d3d.renderTarget.Reset();
			g_d3d.swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
			g_resizeWidth= 0;
			g_resizeHeight= 0;
			createRenderTarget();
		}

		ImGui_ImplDX11_NewFrame();
		ImGui_ImplWin32_NewFrame();
		ImGui::NewFrame();

		drawWindow(state);

		ImGui::Render();

		const float clearColor[4]= {0.1f, 0.1f, 0.1f, 1.0f};
		ID3D11RenderTargetView* renderTarget= g_d3d.renderTarget.Get();
		g_d3d.context->OMSetRenderTargets(1, &renderTarget, nullptr);
		g_d3d.context->ClearRenderTargetView(renderTarget, clearColor);
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

		// The panels pulled out of the main window, each an OS window of its own
		ImGui::UpdatePlatformWindows();
		ImGui::RenderPlatformWindowsDefault();

		g_d3d.swapChain->Present(1, 0);
	}

	if (state.session != nullptr)
	{
		state.session->stop();
		state.session.reset();
	}

	saveAppSettings(state.settingsFolder, state.settings);
	state.preview.clear();

	ImGui_ImplDX11_Shutdown();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();

	g_d3d= Direct3D();
	DestroyWindow(window);
	UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
	return 0;
}
} // namespace

int runTapWindow() { return runWindowLoop(); }
} // namespace mikantap::app
