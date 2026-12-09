#include "TapSession.h"

#include "Clock.h"
#include "GeometryServer.h"
#include "GpuAtlas.h"
#include "Profiler.h"
#include "RelaySignaling.h"
#include "TapControl.h"
#include "TapVideo.h"

#ifdef _WIN32
#include <windows.h>

#include <timeapi.h>
#endif

#include <cstdio>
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

// The widest preview read back from the graphics card
constexpr int k_previewWidth= 640;

// How long a session waits before it tries again a lobby whose editor is
// away. The relay takes 30 joins a minute from one address.
constexpr auto k_editorAwayRetryInterval= std::chrono::seconds(5);

// How long a client's last frame stands before it is sent again. The other
// end reads a stream with no frame for 300 ms as a failing link.
constexpr auto k_clientRepeatInterval= std::chrono::milliseconds(100);

// How often the frame log is written out to its file, so a run that is killed
// leaves all but its last second
constexpr int64_t k_frameLogFlushMicros= 1000000;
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

std::string describeClient(const ClientProxyStatus& client)
{
	if (!client.listenError.empty())
	{
		return client.listenError;
	}

	if (!client.isListening)
	{
		return "not listening until the editor is connected";
	}

	if (!client.hasClient)
	{
		return "waiting for a Mikan client on port " + std::to_string(client.port);
	}

	if (client.clientId.empty())
	{
		return "a client has connected";
	}

	if (!client.target.isSet())
	{
		return client.clientId + " is connected and has no render target yet";
	}

	return client.clientId + " on camera " + std::to_string(client.target.cameraId) + ", "
		   + std::to_string(client.publishes) + " published";
}

TapSession::TapSession(const TapSessionSettings& settings)
	: m_settings(settings)
{
	if (m_settings.useGpu)
	{
		std::string error;

		m_gpu= GpuContext::create(GpuAdapter::hardware, error);

		if (m_gpu)
		{
			m_previewPass= GpuAtlas::create(*m_gpu, error);
		}

		if (!m_previewPass)
		{
			m_gpu.reset();
			m_gpuNote= error;
		}
	}

	if (m_settings.mode == TapMode::mikanClient)
	{
		const auto send= [this](const std::string& message) { return sendToEditor(message); };

		m_geometry= std::make_unique<GeometryServer>(send);
		m_proxy= std::make_unique<ClientProxy>(m_settings.clientPort, m_geometry->getPort(), send,
											   [this] { onClientPublish(); });
	}
	else
	{
		m_source= makeSource();
	}

	if (!m_settings.frameLogPath.empty())
	{
		m_frameLog.open(m_settings.frameLogPath, std::ios::out | std::ios::trunc);

		if (m_frameLog.is_open())
		{
			m_frameLog << "tap_index,published_index,publish_us,submit_us,sent_us,encode_ms,is_new\n";
		}
		else
		{
			std::fprintf(stderr, "the frame log %s could not be opened\n", m_settings.frameLogPath.c_str());
		}
	}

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
	// With the link goes the client's connection to the editor.
	if (m_proxy)
	{
		m_proxy->setEditorPresent(false);
		m_geometry->failPending();
	}

	std::lock_guard<std::mutex> senderLock(m_senderMutex);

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
	senderSettings.layout= m_settings.mode == TapMode::mikanClient ? StreamLayout::client : StreamLayout::picture;

	TapSender::Callbacks callbacks;

	callbacks.onStateChanged= [this](LinkState state) { queueLinkState(state); };

	// To a Spout sender's session the editor sends nothing this end acts on.
	if (m_settings.mode == TapMode::mikanClient)
	{
		callbacks.onMessage= [this](const std::string& message) { onEditorMessage(message); };
	}

	m_sender= TapSender::create(std::make_unique<RelaySignaling>(m_settings.relayUrl), m_settings.lobbyCode,
								senderSettings, std::move(callbacks));
}

TapSession::~TapSession()
{
	stop();

	// Their threads send on the link, so they go before it does.
	m_proxy.reset();
	m_geometry.reset();
}

void TapSession::stop()
{
	m_isStopping= true;

	if (m_worker.joinable())
	{
		m_worker.join();
	}

	if (m_proxy)
	{
		m_proxy->setEditorPresent(false);
		m_geometry->failPending();
	}
}

bool TapSession::sendToEditor(const std::string& message)
{
	std::lock_guard<std::mutex> lock(m_senderMutex);
	return m_sender && m_sender->sendMessage(message);
}

void TapSession::onEditorMessage(const std::string& message)
{
	if (isControlMessage(message))
	{
		m_geometry->onControlMessage(message);
	}
	else
	{
		m_proxy->onEditorMessage(message);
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

void TapSession::onClientPublish()
{
	MIKANTAP_EVENT("client publish");

	{
		std::lock_guard<std::mutex> lock(m_wakeMutex);
		m_isPublishWaiting= true;
	}

	m_wakeCondition.notify_one();
}

void TapSession::waitForNextFrame(std::chrono::steady_clock::time_point due,
								  std::chrono::steady_clock::time_point earliest)
{
	MIKANTAP_ZONE("wait for the next frame");

	bool isWoken= false;

	{
		std::unique_lock<std::mutex> lock(m_wakeMutex);

		isWoken= m_wakeCondition.wait_until(lock, due, [this] { return m_isPublishWaiting; });
		m_isPublishWaiting= false;
	}

	// A client that publishes faster than the frame rate is held near it.
	if (isWoken)
	{
		std::this_thread::sleep_until(earliest < due ? earliest : due);
	}
}

void TapSession::queueLinkState(LinkState state)
{
	std::lock_guard<std::mutex> lock(m_eventMutex);
	m_linkStates.push_back(state);
}

void TapSession::runWorker()
{
	MIKANTAP_THREAD_NAME("tap session");

#ifdef _WIN32
	// The default timer granularity would bunch frames together.
	timeBeginPeriod(1);
#endif

	const auto frameInterval= std::chrono::duration_cast<std::chrono::steady_clock::duration>(
		std::chrono::duration<double>(1.0 / double(m_settings.fps > 0 ? m_settings.fps : 60)));
	// A published frame is sent at once, but no sooner after the last than
	// this, which leaves room for a client whose frames come unevenly.
	const auto shortestInterval= frameInterval * 3 / 4;
	// A Spout sender's picture goes every frame, new or not. A client's frame
	// goes when it is published, and again only when none has followed it
	// for a while, so the other end decodes little that it has already seen.
	const bool isClient= m_settings.mode == TapMode::mikanClient;
	const auto repeatInterval=
		isClient ? std::chrono::duration_cast<std::chrono::steady_clock::duration>(k_clientRepeatInterval)
				 : frameInterval;
	auto due= std::chrono::steady_clock::now();
	auto repeatDue= due;
	auto earliest= due;

	while (!m_isStopping.load())
	{
		const auto start= std::chrono::steady_clock::now();
		const bool isDue= start >= due;

		handleLinkStates();
		waitForEditor();
		capturePicture();

		if (isClient ? m_isFrameNew || start >= repeatDue : isDue)
		{
			submitPicture();
			earliest= start + shortestInterval;
			repeatDue= start + repeatInterval;
		}

		if (isDue)
		{
			// A worker that fell far behind starts again from now rather
			// than rushing through the frames it missed.
			due+= frameInterval;

			if (due < start)
			{
				due= start + frameInterval;
			}
		}

		updateSnapshot();
		waitForNextFrame(due, earliest);
	}

	m_sender->close();

	if (m_frameLog.is_open())
	{
		m_frameLog.flush();
	}

	updateSnapshot();

#ifdef _WIN32
	timeEndPeriod(1);
#endif

	std::lock_guard<std::mutex> lock(m_snapshotMutex);
	m_snapshot.isRunning= false;
}

void TapSession::handleLinkStates()
{
	MIKANTAP_ZONE("link states");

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

			// Ahead of anything the client sends, so the editor knows before
			// the client asks for its camera
			if (m_settings.mode == TapMode::mikanClient)
			{
				m_sender->sendMessage(formatControlMessage(k_controlVerbCan, {k_controlAbilityPair}));
			}
		}

		// The lobby was entered, so the editor is there.
		if (state == LinkState::connecting || state == LinkState::connected)
		{
			m_isWaitingForEditor= false;
		}

		// A client is served only while there is an editor to pass it on to.
		if (m_proxy && (state == LinkState::connected || state == LinkState::ended))
		{
			m_proxy->setEditorPresent(state == LinkState::connected);

			if (state == LinkState::ended)
			{
				m_geometry->failPending();
			}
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

// A client's pictures are where it last said they are.
void TapSession::followClient()
{
	const ClientTarget target= m_proxy->getStatus().target;

	if (!(target == m_sourceTarget))
	{
		m_sourceTarget= target;
		m_source= target.isSet() ? makeSource() : nullptr;
		m_frame= CapturedFrame();
		m_hasPicture= false;
	}
}

// The source for the mode, and for the client's target in mikanClient mode
std::unique_ptr<CaptureSource> TapSession::makeSource()
{
	if (m_settings.mode == TapMode::mikanClient)
	{
		// A source that is told when a frame arrives wakes the worker as a
		// publish does.
		return makeClientSource(m_sourceTarget, m_gpu.get(), [this] { onClientPublish(); });
	}

	return makeSenderSource(m_settings.senderName, m_gpu.get());
}

// From here the pictures go through memory. The source goes before the
// device it captures on.
void TapSession::leaveGpu(const std::string& reason)
{
	m_source.reset();
	m_frame= CapturedFrame();
	m_hasPicture= false;
	m_previewPass.reset();

	if (m_sender)
	{
		m_sender->releaseGpu();
	}

	m_gpu.reset();
	m_gpuNote= reason;

	if (m_settings.mode != TapMode::mikanClient || m_sourceTarget.isSet())
	{
		m_source= makeSource();
	}
}

void TapSession::capturePicture()
{
	MIKANTAP_ZONE("capture picture");

	int64_t publishedIndex= -1;
	int64_t publishMicros= 0;

	if (m_proxy)
	{
		followClient();

		// The three buffers of a frame are read once the client has published
		// them, so they are of one frame. A source that tells which frame each
		// buffer is of is read whenever it has a whole one.
		const bool isPublished= m_proxy->takePublishes(publishedIndex, publishMicros) != 0;

		if (!isPublished && !(m_source && m_source->tellsPublishedIndex()))
		{
			return;
		}
	}

	if (!m_source || !m_source->capture(m_frame) || m_frame.width < 2 || m_frame.height < 2)
	{
		// A sender this session's device cannot open is read through memory.
		if (m_gpu && m_source && m_source->isOutOfReach())
		{
			leaveGpu("the sender is on another graphics adapter");
		}

		// Nothing new: the last picture stands and is sent again.
		return;
	}

	if (m_source->tellsPublishedIndex())
	{
		publishedIndex= m_frame.publishedIndex;
		publishMicros= m_frame.arrivalMicros;
	}

	m_hasPicture= true;
	m_isFrameNew= true;
	m_framePublishedIndex= publishedIndex;
	m_framePublishMicros= publishMicros;
	m_pictureSerial++;

	updatePreview();
}

void TapSession::submitPicture()
{
	MIKANTAP_ZONE("submit picture");

	if (m_linkState != LinkState::connected || !m_hasPicture)
	{
		return;
	}

	if (!m_frameLog.is_open())
	{
		sendPicture();
		m_isFrameNew= false;
		return;
	}

	const bool isNew= m_isFrameNew;
	const uint64_t framesBefore= m_sender->getStats().framesEncoded;
	const int64_t submitMicros= nowMicros();

	sendPicture();
	m_isFrameNew= false;

	const int64_t sentMicros= nowMicros();
	const TapSenderStats stats= m_sender->getStats();

	// A submit that sent nothing gets no row.
	if (stats.framesEncoded != framesBefore)
	{
		char row[160];
		const int length= std::snprintf(row, sizeof(row), "%u,%lld,%lld,%lld,%lld,%.3f,%d\n", stats.lastFrameIndex,
										(long long)m_framePublishedIndex, (long long)m_framePublishMicros,
										(long long)submitMicros, (long long)sentMicros, stats.encodeMs, isNew ? 1 : 0);

		if (length > 0)
		{
			m_frameLog.write(row, length);
		}
	}

	if (sentMicros - m_frameLogFlushMicros >= k_frameLogFlushMicros)
	{
		m_frameLog.flush();
		m_frameLogFlushMicros= sentMicros;
	}
}

void TapSession::sendPicture()
{
	if (m_frame.colorTexture != nullptr && m_gpu)
	{
		const bool isClient= m_settings.mode == TapMode::mikanClient;
		const GpuAtlasSources sources{m_frame.colorTexture, isClient ? m_frame.depthTexture : nullptr,
									  isClient ? m_frame.shadowTexture : nullptr};
		const bool isChanged= m_isFrameNew;

		m_isFrameNew= false;

		if (!m_sender->submitTextures(*m_gpu, sources, isClient ? k_clientFitWidth : 0, isChanged,
									  m_framePublishedIndex))
		{
			leaveGpu(m_sender->getStats().gpuError);
		}

		return;
	}

	const RgbaPictureView color{m_frame.color.data(), m_frame.width, m_frame.height, m_frame.width * 4};

	if (m_settings.mode != TapMode::mikanClient)
	{
		m_sender->submitPicture(color);
		return;
	}

	ClientPictureView frame;

	frame.color= color;

	if (!m_frame.depth.empty())
	{
		frame.depth=
			RgbaPictureView{m_frame.depth.data(), m_frame.depthWidth, m_frame.depthHeight, m_frame.depthWidth * 4};
	}

	if (!m_frame.shadow.empty())
	{
		frame.shadow=
			RgbaPictureView{m_frame.shadow.data(), m_frame.shadowWidth, m_frame.shadowHeight, m_frame.shadowWidth * 4};
	}

	m_sender->submitClientPicture(frame, m_framePublishedIndex);
}

void TapSession::updateSnapshot()
{
	const TapSenderStats stats= m_sender->getStats();
	const ClientProxyStatus client= m_proxy ? m_proxy->getStatus() : ClientProxyStatus();

	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	m_snapshot.mode= m_settings.mode;
	m_snapshot.client= client;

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
	m_snapshot.isAtlasOnGpu= m_gpu != nullptr;
	m_snapshot.gpuNote= m_gpuNote;
	m_snapshot.capture= m_source ? m_source->getStatus() : CaptureStatus();
}

void TapSession::updatePreview()
{
	MIKANTAP_ZONE("update preview");

	const auto now= std::chrono::steady_clock::now();

	if (now - m_lastPreviewTime < k_previewInterval)
	{
		return;
	}

	m_lastPreviewTime= now;

	if (m_frame.colorTexture != nullptr && m_previewPass)
	{
		// A small copy drawn on the card, so the whole picture is never read back
		std::vector<uint8_t> pixels;
		std::string error;
		int width= 0;
		int height= 0;

		if (!m_previewPass->readPreview(m_frame.colorTexture, k_previewWidth, pixels, width, height, error))
		{
			return;
		}

		std::lock_guard<std::mutex> lock(m_snapshotMutex);

		m_previewPixels= std::move(pixels);
		m_previewWidth= width;
		m_previewHeight= height;
		m_previewSerial= m_pictureSerial;
		return;
	}

	std::lock_guard<std::mutex> lock(m_snapshotMutex);

	m_previewPixels= m_frame.color;
	m_previewWidth= m_frame.width;
	m_previewHeight= m_frame.height;
	m_previewSerial= m_pictureSerial;
}
} // namespace mikantap::app
