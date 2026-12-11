#include "TapPanels.h"

#include "AppSettings.h"
#include "CaptureSource.h"
#include "TapSession.h"

// The calls that build the default layout
#include <imgui_internal.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace mikantap::app
{
namespace
{
constexpr float k_checkerSize= 12.0f;

// The panels. Dear ImGui keeps the saved layout by these names.
constexpr const char* k_connectionPanel= "Connection";
constexpr const char* k_statusPanel= "Status";
constexpr const char* k_picturePanel= "Picture";
// The share of the window's height the default layout gives the Connection
// panel, and the share of what is left that it gives the Picture panel
constexpr float k_connectionHeightRatio= 0.33f;
constexpr float k_pictureHeightRatio= 0.50f;

// What a sender is on this system
#ifdef _WIN32
constexpr const char* k_senderLabel= "Spout sender";
constexpr const char* k_senderChoice= "A Spout sender";
constexpr const char* k_layoutFileName= "\\imgui.ini";
#elif defined(__APPLE__)
constexpr const char* k_senderLabel= "Syphon server";
constexpr const char* k_senderChoice= "A Syphon server";
constexpr const char* k_layoutFileName= "/imgui.ini";
#else
constexpr const char* k_senderLabel= "PipeWire node";
constexpr const char* k_senderChoice= "A PipeWire node";
constexpr const char* k_layoutFileName= "/imgui.ini";
#endif

const ImVec4 k_warningColor(1.0f, 0.4f, 0.3f, 1.0f);

// Draws the picture over a checkerboard, so its transparent parts show as such
void drawPreview(const PreviewSurface& preview)
{
	const int width= preview.getWidth();
	const int height= preview.getHeight();

	if (preview.getTextureId() == ImTextureID() || width <= 0 || height <= 0)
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

	const float scale= std::min(room.x / float(width), room.y / float(height));
	const ImVec2 size(float(width) * scale, float(height) * scale);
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

	ImGui::Image(ImTextureRef(preview.getTextureId()), size);
}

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

// Has the window let go of its graphics context for as long as this lives
class ContextLoan
{
public:
	explicit ContextLoan(WindowContext* context)
		: m_context(context)
	{
		if (m_context != nullptr)
		{
			m_context->release();
		}
	}

	~ContextLoan()
	{
		if (m_context != nullptr)
		{
			m_context->take();
		}
	}

	ContextLoan(const ContextLoan&)= delete;
	ContextLoan& operator=(const ContextLoan&)= delete;

private:
	WindowContext* m_context;
};

struct WindowState
{
	std::string settingsFolder;
	AppSettings settings;
	std::string lobbyCode;
	std::vector<std::string> senderNames;
	std::unique_ptr<TapSession> session;
	PreviewSurface* preview= nullptr;
	WindowContext* context= nullptr;
	uint64_t previewSerial= 0;
	std::vector<uint8_t> previewPixels;
};

void refreshSenders(WindowState& state)
{
	state.senderNames= listSenders();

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
	const float labelWidth= ImGui::CalcTextSize(k_senderLabel).x + style.ItemInnerSpacing.x;
	const float refreshWidth= ImGui::CalcTextSize("Refresh").x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;

	ImGui::BeginDisabled(isRunning);
	ImGui::PushItemWidth(-labelWidth);

	inputText("Relay", state.settings.relayUrl);
	inputText("Your name", state.settings.displayName);
	inputText("Lobby code", state.lobbyCode, ImGuiInputTextFlags_CharsUppercase);

	// What is sent: a sender's picture, or a Mikan client on this machine,
	// which finds MikanTap where it would find an editor
	const char* const sources[]= {k_senderChoice, "A Mikan client"};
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

	if (ImGui::BeginCombo(k_senderLabel, state.settings.lastSender.c_str()))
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

			state.preview->clear();
			state.previewSerial= 0;

			const ContextLoan loan(state.context);

			state.session= std::make_unique<TapSession>(settings);
		}

		ImGui::EndDisabled();
		return;
	}

	if (ImGui::Button("Disconnect"))
	{
		// Waits up to a second for the editor to answer the goodbye.
		const ContextLoan loan(state.context);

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
				state.preview->update(state.previewPixels, width, height);
			}

			drawPreview(*state.preview);
		}
		else
		{
			ImGui::TextDisabled("Not connected.");
		}
	}

	ImGui::End();
}
} // namespace

struct TapPanels::State : WindowState
{
	std::string layoutPath;
};

TapPanels::TapPanels(PreviewSurface& preview, WindowContext* context)
	: m_state(std::make_unique<State>())
{
	m_state->preview= &preview;
	m_state->context= context;
	m_state->settingsFolder= getSettingsFolder();
	m_state->settings= loadAppSettings(m_state->settingsFolder);
	m_state->lobbyCode= m_state->settings.lastLobbyCode;
	refreshSenders(*m_state);

	if (!m_state->settingsFolder.empty())
	{
		m_state->layoutPath= m_state->settingsFolder + k_layoutFileName;
	}
}

TapPanels::~TapPanels()= default;

const std::string& TapPanels::getLayoutPath() const { return m_state->layoutPath; }

void TapPanels::draw() { drawWindow(*m_state); }

void TapPanels::close()
{
	if (m_state->session != nullptr)
	{
		const ContextLoan loan(m_state->context);

		m_state->session->stop();
		m_state->session.reset();
	}

	saveAppSettings(m_state->settingsFolder, m_state->settings);
	m_state->preview->clear();
}
} // namespace mikantap::app
