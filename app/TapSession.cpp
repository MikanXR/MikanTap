#include "TapSession.h"

#include "RelaySignaling.h"
#include "TapVideo.h"

#include <windows.h>

#include <timeapi.h>

#include <utility>

namespace mikantap::app
{
namespace
{
// A STUN server for finding this machine's public address, used beside
// whatever servers the lobby gives
const char* const k_defaultStunHost= "stun.cloudflare.com";
constexpr uint16_t k_defaultStunPort= 3478;

// How often the preview is copied out for the UI
constexpr auto k_previewInterval= std::chrono::milliseconds(66);

// How long a session waits before it tries again a lobby whose editor is
// away. The relay takes 30 joins a minute from one address.
constexpr auto k_editorAwayRetryInterval= std::chrono::seconds(5);
} // namespace

const char* describeLinkState(LinkState state, bool isAwaitingAccept)
{
	switch (state)
	{
	case LinkState::waiting:
		return "joining the lobby";
	case LinkState::connecting:
		return isAwaitingAccept ? "waiting to be accepted" : "connecting";
	case LinkState::connected:
		return "connected";
	case LinkState::ended:
		return "ended";
	}

	return "unknown";
}

const char* describeLink(const TapSessionSnapshot& snapshot)
{
	return snapshot.isWaitingForEditor ? "waiting for the editor"
									   : describeLinkState(snapshot.linkState, snapshot.isAwaitingAccept);
}

TapSession::TapSession(const TapSessionSettings& settings)
	: m_settings(settings)
{
	m_capture= std::make_unique<SpoutCapture>(m_settings.senderName);

	{
		std::lock_guard<std::mutex> lock(m_snapshotMutex);
		m_snapshot.isRunning= true;
	}

	openLink();
	m_worker= std::thread([this] { runWorker(); });
}

// Joins the lobby with a new link. The one before, when there was one, is
// gone before the new one starts, and so is whatever it had queued.
void TapSession::openLink()
{
	m_sender.reset();

	{
		std::lock_guard<std::mutex> lock(m_eventMutex);
		m_linkStates.clear();
	}

	m_linkState= LinkState::waiting;

	TapSenderSettings senderSettings;
	IceServer stunServer;

	stunServer.kind= IceServer::Kind::stun;
	stunServer.host= k_defaultStunHost;
	stunServer.port= k_defaultStunPort;
	senderSettings.link.iceServers.push_back(stunServer);
	senderSettings.link.forceRelay= m_settings.forceRelay;
	senderSettings.link.displayName= m_settings.displayName;
	senderSettings.fps= m_settings.fps;

	TapSender::Callbacks callbacks;

	// The editor sends nothing this end acts on, so the message callback is left unset
	callbacks.onStateChanged= [this](LinkState state) { queueLinkState(state); };

	m_sender= TapSender::create(std::make_unique<RelaySignaling>(m_settings.relayUrl), m_settings.lobbyCode,
								senderSettings, std::move(callbacks));
}

TapSession::~TapSession() { stop(); }

void TapSession::stop()
{
	m_isStopping= true;

	if (m_worker.joinable())
	{
		m_worker.join();
	}
}

TapSessionSnapshot TapSession::getSnapshot() const
{
	std::lock_guard<std::mutex> lock(m_snapshotMutex);
	return m_snapshot;
}

bool TapSession::getPreview(uint64_t& inOutSerial, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight) const
{
	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	if (m_previewSerial == inOutSerial || m_previewPixels.empty())
	{
		return false;
	}

	inOutSerial= m_previewSerial;
	outPixels= m_previewPixels;
	outWidth= m_previewWidth;
	outHeight= m_previewHeight;
	return true;
}

void TapSession::queueLinkState(LinkState state)
{
	std::lock_guard<std::mutex> lock(m_eventMutex);
	m_linkStates.push_back(state);
}

void TapSession::runWorker()
{
	// The default timer granularity would bunch frames together.
	timeBeginPeriod(1);

	const auto frameInterval= std::chrono::duration_cast<std::chrono::steady_clock::duration>(
		std::chrono::duration<double>(1.0 / double(m_settings.fps > 0 ? m_settings.fps : 60)));
	auto due= std::chrono::steady_clock::now();

	while (!m_isStopping.load())
	{
		handleLinkStates();
		waitForEditor();
		capturePicture();
		submitPicture();
		updateSnapshot();

		// A worker that fell far behind starts again from now rather than
		// rushing through the frames it missed.
		due+= frameInterval;
		const auto now= std::chrono::steady_clock::now();

		if (due < now - frameInterval)
		{
			due= now;
		}

		std::this_thread::sleep_until(due);
	}

	m_sender->close();

	updateSnapshot();
	timeEndPeriod(1);

	std::lock_guard<std::mutex> lock(m_snapshotMutex);
	m_snapshot.isRunning= false;
}

void TapSession::handleLinkStates()
{
	std::deque<LinkState> states;

	{
		std::lock_guard<std::mutex> lock(m_eventMutex);
		states.swap(m_linkStates);
	}

	for (LinkState state : states)
	{
		m_linkState= state;

		if (state == LinkState::connected)
		{
			m_hasConnected= true;
		}

		// The lobby was entered, so the editor is there.
		if (state == LinkState::connecting || state == LinkState::connected)
		{
			m_isWaitingForEditor= false;
		}
	}
}

// A link that ended because the editor has yet to open its lobby is not the
// end of the session: the lobby is tried again after a wait. Any other end
// stands.
void TapSession::waitForEditor()
{
	if (m_linkState != LinkState::ended)
	{
		return;
	}

	const auto now= std::chrono::steady_clock::now();

	if (m_sender->getStats().link.endKind != LinkEndKind::ownerAway)
	{
		m_isWaitingForEditor= false;
		return;
	}

	if (!m_isWaitingForEditor)
	{
		m_isWaitingForEditor= true;
		m_nextTryTime= now + k_editorAwayRetryInterval;
		return;
	}

	if (now >= m_nextTryTime)
	{
		m_nextTryTime= now + k_editorAwayRetryInterval;
		openLink();
	}
}

void TapSession::capturePicture()
{
	std::vector<uint8_t> pixels;
	int width= 0;
	int height= 0;

	if (!m_capture->capture(pixels, width, height) || width < 2 || height < 2)
	{
		// Nothing new: the last picture stands and is sent again.
		return;
	}

	m_picture= std::move(pixels);
	m_pictureWidth= width;
	m_pictureHeight= height;
	m_hasPicture= true;
	m_pictureSerial++;

	updatePreview();
}

void TapSession::submitPicture()
{
	if (m_linkState != LinkState::connected || !m_hasPicture)
	{
		return;
	}

	RgbaPictureView view;
	view.pixels= m_picture.data();
	view.width= m_pictureWidth;
	view.height= m_pictureHeight;
	view.strideBytes= m_pictureWidth * 4;

	m_sender->submitPicture(view);
}

void TapSession::updateSnapshot()
{
	const TapSenderStats stats= m_sender->getStats();

	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	m_snapshot.linkState= m_linkState;
	m_snapshot.isAwaitingAccept= stats.link.isAwaitingAccept;
	m_snapshot.isWaitingForEditor= m_isWaitingForEditor;
	m_snapshot.hasConnected= m_hasConnected;
	// A wait for the editor is not an end, so it shows no reason for one.
	m_snapshot.endReason= m_isWaitingForEditor ? std::string() : stats.link.endReason;
	m_snapshot.isRelayed= stats.link.isRelayed;
	m_snapshot.targetKbps= stats.link.targetKbps;
	m_snapshot.actualKbps= stats.link.actualKbps;
	m_snapshot.roundTripMs= stats.link.roundTripMs;
	m_snapshot.isAtFloor= stats.link.isAtFloor;
	m_snapshot.encoderDescription= stats.encoderDescription;
	m_snapshot.encoderError= stats.encoderError;
	m_snapshot.pictureWidth= stats.pictureWidth;
	m_snapshot.pictureHeight= stats.pictureHeight;
	m_snapshot.capture= m_capture->getStatus();
}

void TapSession::updatePreview()
{
	const auto now= std::chrono::steady_clock::now();

	if (now - m_lastPreviewTime < k_previewInterval)
	{
		return;
	}

	m_lastPreviewTime= now;

	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	m_previewPixels= m_picture;
	m_previewWidth= m_pictureWidth;
	m_previewHeight= m_pictureHeight;
	m_previewSerial= m_pictureSerial;
}
} // namespace mikantap::app
