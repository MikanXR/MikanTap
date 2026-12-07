#include "AppSettings.h"
#include "Headless.h"
#include "SpoutCapture.h"
#include "TapSession.h"
#include "TapTheme.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// MikanTap: reads one Spout2 sender and sends its pictures to a MikanXR editor
// on another machine, where it appears as a client with a color buffer.
//
// With no arguments it opens a window. --headless runs it from a console.

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using namespace mikantap;
using namespace mikantap::app;
using Microsoft::WRL::ComPtr;

namespace
{
constexpr int k_windowWidth= 720;
constexpr int k_windowHeight= 820;
// The preview is never drawn narrower than this, however little room is left
constexpr float k_previewMinWidth= 160.0f;
constexpr float k_checkerSize= 12.0f;

//-- Command line -----

struct CommandLine
{
	bool isHeadless= false;
	bool isCaptureCheck= false;
	HeadlessOptions options;
};

void printUsage()
{
	std::printf("MikanTap                       open the window\n"
				"MikanTap --headless --code <code> --sender <name> [options]\n"
				"                               send a Spout sender to an editor with no window\n"
				"MikanTap --headless --capture-check --sender <name> --seconds <n>\n"
				"                               only read the sender and print the test picture's frame index\n"
				"\n"
				"  --relay <url>          default %s\n"
				"  --name <display name>  the name the editor shows, default the computer's name\n"
				"  --seconds <n>          run length, default 0: until Ctrl+C\n"
				"  --force-relay          take only a path through the relay's TURN servers\n",
				k_defaultRelayUrl);
}

bool parseCommandLine(int argc, char** argv, CommandLine& commandLine)
{
	for (int index= 1; index < argc; index++)
	{
		const std::string name= argv[index];

		if (name == "--headless")
		{
			commandLine.isHeadless= true;
			continue;
		}

		if (name == "--capture-check")
		{
			commandLine.isCaptureCheck= true;
			continue;
		}

		if (name == "--force-relay")
		{
			commandLine.options.forceRelay= true;
			continue;
		}

		if (index + 1 >= argc)
		{
			return false;
		}

		const char* value= argv[++index];

		if (name == "--code")
		{
			commandLine.options.lobbyCode= value;
		}
		else if (name == "--sender")
		{
			commandLine.options.senderName= value;
		}
		else if (name == "--relay")
		{
			commandLine.options.relayUrl= value;
		}
		else if (name == "--name")
		{
			commandLine.options.displayName= value;
		}
		else if (name == "--seconds")
		{
			commandLine.options.seconds= std::atoi(value);
		}
		else
		{
			return false;
		}
	}

	if (!commandLine.isHeadless)
	{
		return argc == 1;
	}

	if (commandLine.options.senderName.empty() || commandLine.options.seconds < 0)
	{
		return false;
	}

	return commandLine.isCaptureCheck ? commandLine.options.seconds > 0 : !commandLine.options.lobbyCode.empty();
}

std::string getComputerName()
{
	char name[MAX_COMPUTERNAME_LENGTH + 1]= {};
	DWORD size= DWORD(sizeof(name));

	return GetComputerNameA(name, &size) ? std::string(name) : std::string("MikanTap");
}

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

		// As large as the room left in the window allows, and never enlarged
		const ImVec2 room= ImGui::GetContentRegionAvail();
		const float scale= std::max(
			std::min({1.0f, room.x / float(m_width), room.y / float(m_height)}), k_previewMinWidth / float(m_width));
		const ImVec2 size(float(m_width) * scale, float(m_height) * scale);
		const ImVec2 origin= ImGui::GetCursorScreenPos();
		ImDrawList* drawList= ImGui::GetWindowDrawList();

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

	ImGui::BeginDisabled(isRunning);

	inputText("Relay", state.settings.relayUrl);
	inputText("Your name", state.settings.displayName);
	inputText("Lobby code", state.lobbyCode, ImGuiInputTextFlags_CharsUppercase);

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
		const bool canConnect= !code.empty() && !state.settings.lastSender.empty() && !state.settings.relayUrl.empty();

		ImGui::BeginDisabled(!canConnect);

		if (ImGui::Button("Connect"))
		{
			saveAppSettings(state.settingsFolder, state.settings);

			TapSessionSettings settings;
			settings.relayUrl= trim(state.settings.relayUrl);
			settings.lobbyCode= code;
			settings.displayName= trim(state.settings.displayName);
			settings.senderName= state.settings.lastSender;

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

void drawStatus(const TapSessionSnapshot& snapshot)
{
	ImGui::SeparatorText("Link");

	if (snapshot.linkState == LinkState::connected)
	{
		ImGui::Text("Connected, %s.", snapshot.isRelayed ? "through the relay" : "directly");
		ImGui::Text("Sending %d kbps of a target %d kbps. Round trip %.0f ms.", snapshot.actualKbps,
					snapshot.targetKbps, snapshot.roundTripMs);

		if (snapshot.isAtFloor)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f),
							   "The link is too slow: the picture is at the lowest rate it can be sent at.");
		}
	}
	else if (snapshot.linkState == LinkState::ended)
	{
		ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Ended: %s", snapshot.endReason.c_str());
	}
	else
	{
		ImGui::Text("%s", describeLinkState(snapshot.linkState, snapshot.isAwaitingAccept));
	}

	ImGui::SeparatorText("Editor");

	if (snapshot.rpc.state == RpcState::failed)
	{
		ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Failed at %s%s%s: %s", snapshot.rpc.failedMethod.c_str(),
						   snapshot.rpc.failedResultCode.empty() ? "" : ", ", snapshot.rpc.failedResultCode.c_str(),
						   snapshot.rpc.failureText.c_str());
	}
	else
	{
		ImGui::Text("%s", describeRpcState(snapshot.rpc.state));
	}

	if (snapshot.rpc.cameraHasNoVideoSource)
	{
		ImGui::Text("Camera %d. The editor's camera has no video source.", snapshot.rpc.cameraId);
	}
	else if (snapshot.rpc.cameraId >= 0)
	{
		ImGui::Text("Camera %d, which asks for %dx%d. Its compositor is %s.", snapshot.rpc.cameraId,
					snapshot.rpc.editorPixelWidth, snapshot.rpc.editorPixelHeight,
					snapshot.rpc.isCompositorRunning ? "running" : "not running");
	}

	if (snapshot.rpc.state == RpcState::publishing)
	{
		ImGui::Text("%llu pictures published at %dx%d.", (unsigned long long)snapshot.rpc.publishedPictures,
					snapshot.rpc.allocatedWidth, snapshot.rpc.allocatedHeight);
	}

	ImGui::SeparatorText("Encoder");

	if (!snapshot.encoderError.empty())
	{
		ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "%s", snapshot.encoderError.c_str());
	}
	else
	{
		ImGui::TextWrapped("%s",
						   snapshot.encoderDescription.empty() ? "Not open yet." : snapshot.encoderDescription.c_str());
	}

	if (snapshot.pictureWidth > 0)
	{
		ImGui::Text("Pictures of %dx%d.", snapshot.pictureWidth, snapshot.pictureHeight);
	}

	ImGui::SeparatorText("Capture");
	ImGui::Text("\"%s\": %s.", snapshot.capture.senderName.c_str(), describeCaptureState(snapshot.capture.state));

	if (snapshot.capture.width > 0)
	{
		ImGui::Text("%dx%d, texture format %d, %llu pictures read.", snapshot.capture.width, snapshot.capture.height,
					snapshot.capture.textureFormat, (unsigned long long)snapshot.capture.picturesCaptured);
	}
}

void drawWindow(WindowState& state)
{
	const ImGuiViewport* viewport= ImGui::GetMainViewport();

	ImGui::SetNextWindowPos(viewport->WorkPos);
	ImGui::SetNextWindowSize(viewport->WorkSize);
	ImGui::Begin("MikanTap", nullptr,
				 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

	drawSettings(state);
	drawConnectButton(state);

	if (state.session != nullptr)
	{
		int width= 0;
		int height= 0;

		if (state.session->getPreview(state.previewSerial, state.previewPixels, width, height))
		{
			state.preview.update(state.previewPixels, width, height);
		}

		drawStatus(state.session->getSnapshot());
		ImGui::SeparatorText("Picture");
		state.preview.draw();
	}

	ImGui::End();
}

int runWindow()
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
	refreshSenders(state);

	// ImGui keeps a pointer to the file name, so it lives as long as ImGui.
	const std::string iniPath= state.settingsFolder.empty() ? std::string() : state.settingsFolder + "\\imgui.ini";

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io= ImGui::GetIO();
	io.IniFilename= iniPath.empty() ? nullptr : iniPath.c_str();
	io.ConfigFlags|= ImGuiConfigFlags_NavEnableKeyboard;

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

int main(int argc, char** argv)
{
	CommandLine commandLine;

	if (!parseCommandLine(argc, argv, commandLine))
	{
		printUsage();
		return 1;
	}

	if (!commandLine.isHeadless)
	{
		return runWindow();
	}

	HeadlessOptions& options= commandLine.options;

	if (options.relayUrl.empty())
	{
		options.relayUrl= k_defaultRelayUrl;
	}

	if (options.displayName.empty())
	{
		options.displayName= getComputerName();
	}

	return commandLine.isCaptureCheck ? runCaptureCheck(options) : runHeadless(options);
}
