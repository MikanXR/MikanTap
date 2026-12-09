#include "TapWindow.h"

#include "TapPanels.h"
#include "TapTheme.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <cstring>
#include <string>
#include <vector>

// MikanTap's window on Windows: a Win32 window drawn with Direct3D 11.

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace mikantap::app
{
using Microsoft::WRL::ComPtr;

namespace
{
constexpr int k_windowWidth= 720;
constexpr int k_windowHeight= 820;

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
class PreviewTexture : public PreviewSurface
{
public:
	void update(const std::vector<uint8_t>& pixels, int width, int height) override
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

	void clear() override
	{
		m_view.Reset();
		m_texture.Reset();
		m_width= 0;
		m_height= 0;
	}

	ImTextureID getTextureId() const override { return ImTextureID(m_view.Get()); }
	int getWidth() const override { return m_width; }
	int getHeight() const override { return m_height; }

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

	PreviewTexture preview;
	TapPanels panels(preview);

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

		panels.draw();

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

	panels.close();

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
