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

// How long stop() waits for the editor to answer the goodbye requests
constexpr auto k_shutdownWait= std::chrono::milliseconds(1000);

// How often the preview is copied out for the UI
constexpr auto k_previewInterval= std::chrono::milliseconds(66);

// What the editor is told about MikanTap
constexpr const char* k_appName= "MikanTap";
constexpr const char* k_appVersion= "1";
constexpr const char* k_engineName= "Spout2";
constexpr const char* k_engineVersion= "2.007h";

RpcClientInfo makeClientInfo(const std::string& displayName)
{
	RpcClientInfo info;

	// The editor keys a client by its id, so two taps need two names.
	info.clientId= displayName.empty() ? k_appName : std::string(k_appName) + "-" + displayName;
	info.engineName= k_engineName;
	info.engineVersion= k_engineVersion;
	info.applicationName= k_appName;
	info.applicationVersion= k_appVersion;

	return info;
}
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

TapSession::TapSession(const TapSessionSettings& settings)
	: m_settings(settings)
{
	m_capture= std::make_unique<SpoutCapture>(m_settings.senderName);

	// The rpc client is only ever used on the worker, after m_sender is set.
	m_rpcClient= std::make_unique<MikanRpcClient>([this](const std::string& message)
												  { return m_sender != nullptr && m_sender->sendMessage(message); },
												  makeClientInfo(m_settings.displayName));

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

	callbacks.onStateChanged= [this](LinkState state)
	{
		LinkEvent event;
		event.isStateChange= true;
		event.state= state;
		queueLinkEvent(std::move(event));
	};

	callbacks.onMessage= [this](const std::string& message)
	{
		LinkEvent event;
		event.message= message;
		queueLinkEvent(std::move(event));
	};

	{
		std::lock_guard<std::mutex> lock(m_snapshotMutex);
		m_snapshot.isRunning= true;
	}

	m_sender= TapSender::create(std::make_unique<RelaySignaling>(m_settings.relayUrl), m_settings.lobbyCode,
								senderSettings, std::move(callbacks));
	m_worker= std::thread([this] { runWorker(); });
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

void TapSession::queueLinkEvent(LinkEvent event)
{
	std::lock_guard<std::mutex> lock(m_eventMutex);
	m_linkEvents.push_back(std::move(event));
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
		handleLinkEvents();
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

	shutDownRpc();
	m_sender->close();

	updateSnapshot();
	timeEndPeriod(1);

	std::lock_guard<std::mutex> lock(m_snapshotMutex);
	m_snapshot.isRunning= false;
}

void TapSession::handleLinkEvents()
{
	std::deque<LinkEvent> events;

	{
		std::lock_guard<std::mutex> lock(m_eventMutex);
		events.swap(m_linkEvents);
	}

	for (const LinkEvent& event : events)
	{
		if (!event.isStateChange)
		{
			m_rpcClient->handleMessage(event.message);
			continue;
		}

		m_linkState= event.state;

		if (event.state == LinkState::connected)
		{
			m_hasConnected= true;
			m_rpcClient->handleLinkConnected();
		}
		else if (event.state == LinkState::ended)
		{
			m_rpcClient->handleLinkEnded();
		}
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

	// A picture with an odd side loses its last column or row on the way, so
	// the editor's color buffer is the even size.
	m_rpcClient->setPictureSize(width & ~1, height & ~1);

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
	m_rpcClient->handlePictureSubmitted();
}

void TapSession::shutDownRpc()
{
	m_rpcClient->shutdown();

	const auto deadline= std::chrono::steady_clock::now() + k_shutdownWait;

	while (!m_rpcClient->isShutDown() && m_linkState == LinkState::connected
		   && std::chrono::steady_clock::now() < deadline)
	{
		// Pictures go on while waiting, so the link does not read as failing.
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		handleLinkEvents();
		submitPicture();
	}
}

void TapSession::updateSnapshot()
{
	const TapSenderStats stats= m_sender->getStats();

	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	m_snapshot.linkState= m_linkState;
	m_snapshot.isAwaitingAccept= stats.link.isAwaitingAccept;
	m_snapshot.hasConnected= m_hasConnected;
	m_snapshot.endReason= stats.link.endReason;
	m_snapshot.isRelayed= stats.link.isRelayed;
	m_snapshot.targetKbps= stats.link.targetKbps;
	m_snapshot.actualKbps= stats.link.actualKbps;
	m_snapshot.roundTripMs= stats.link.roundTripMs;
	m_snapshot.isAtFloor= stats.link.isAtFloor;
	m_snapshot.encoderDescription= stats.encoderDescription;
	m_snapshot.encoderError= stats.encoderError;
	m_snapshot.pictureWidth= stats.pictureWidth;
	m_snapshot.pictureHeight= stats.pictureHeight;
	m_snapshot.rpc= m_rpcClient->getStatus();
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
