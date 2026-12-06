#include "PeerSession.h"

#include "LinkDiagnostics.h"
#include "Log.h"
#include "RelaySignaling.h"
#include "SyntheticVideo.h"

#ifdef MIKANTAP_HAS_CODEC
#include "TestPattern.h"
#endif

#include <rtc/rtc.hpp>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <timeapi.h>
#endif

using mikantap::LinkState;

namespace
{
constexpr int k_waitForTapSeconds= 600;
constexpr int k_connectTimeoutSeconds= 60;
constexpr int k_receiverGraceSeconds= 20;
constexpr int k_pingIntervalMs= 100;

const char* const k_defaultStunHost= "stun.cloudflare.com";
constexpr uint16_t k_defaultStunPort= 3478;
} // namespace

PeerSession::PeerSession(const Options& options)
	: m_options(options)
{
}

PeerSession::~PeerSession()
{
	// The links go first: their callbacks use everything else here.
	m_senderLink.reset();
	m_receiverLink.reset();
}

// The ICE server file holds one server per line:
//   stun <host> <port>
//   turn <host> <port> <username> <credential>
mikantap::LinkSettings PeerSession::makeLinkSettings() const
{
	mikantap::LinkSettings settings;
	int stunServers= 0;
	int turnServers= 0;

	if (!m_options.iceServersPath.empty())
	{
		std::ifstream file(m_options.iceServersPath);
		std::string line;

		if (!file)
		{
			logLine("ice: cannot read %s", m_options.iceServersPath.c_str());
		}

		while (std::getline(file, line))
		{
			std::istringstream fields(line);
			std::string kind;
			mikantap::IceServer server;
			int port= 0;

			fields >> kind >> server.host >> port;
			server.port= uint16_t(port);

			if (kind == "stun" && port > 0)
			{
				server.kind= mikantap::IceServer::Kind::stun;
				settings.iceServers.push_back(server);
				stunServers++;
			}
			else if (kind == "turn" && port > 0)
			{
				fields >> server.username >> server.credential;
				server.kind= mikantap::IceServer::Kind::turnUdp;
				settings.iceServers.push_back(server);
				turnServers++;
			}
		}
	}

	if (stunServers == 0)
	{
		mikantap::IceServer server;
		server.host= k_defaultStunHost;
		server.port= k_defaultStunPort;
		settings.iceServers.push_back(server);
	}

	logLine("ice: %d TURN server(s) from the file, relay %s", turnServers,
			m_options.forceRelay ? "forced" : "as fallback");

	settings.forceRelay= m_options.forceRelay;
	settings.displayName= m_options.isHost ? "taptest host" : "taptest tap";

	if (m_options.adapt)
	{
		settings.ceilingKbps= m_options.bitrateKbps;
		settings.floorKbps= std::min(m_options.floorKbps, m_options.bitrateKbps);
		settings.startKbps= std::min(m_options.startBitrateKbps, m_options.bitrateKbps);
	}
	else
	{
		// A floor equal to the ceiling leaves the rate nowhere to go.
		settings.ceilingKbps= m_options.bitrateKbps;
		settings.floorKbps= m_options.bitrateKbps;
		settings.startKbps= m_options.bitrateKbps;
	}

	return settings;
}

void PeerSession::handleState(LinkState state)
{
	static const char* const names[]= {"waiting", "connecting", "connected", "ended"};

	logLine("link: %s", names[int(state)]);

	std::lock_guard<std::mutex> lock(m_mutex);

	if (state == LinkState::connected)
	{
		m_connectedMicros= nowMicros();
	}

	m_state= state;
	m_condition.notify_all();
}

bool PeerSession::waitForConnection(int timeoutSeconds)
{
	std::unique_lock<std::mutex> lock(m_mutex);

	m_condition.wait_for(lock, std::chrono::seconds(timeoutSeconds),
						 [this] { return m_state == LinkState::connected || m_state == LinkState::ended; });

	return m_state == LinkState::connected;
}

std::string PeerSession::describePath(const mikantap::LinkStats& stats) const
{
	return std::string(stats.isRelayed ? "RELAYED" : "DIRECT") + " (local " + stats.localAddress + ", remote "
		   + stats.remoteAddress + ")";
}

int PeerSession::runSender()
{
	const mikantap::LinkSettings settings= makeLinkSettings();
	mikantap::SenderLink::Callbacks callbacks;

	m_targetKbps= settings.startKbps;

	callbacks.onStateChanged= [this](LinkState state) { handleState(state); };

	callbacks.onMessage= [this](const std::string& message)
	{
		long long t0= 0;

		// The host's ping, answered with this machine's clock so the host can
		// line the two clocks up.
		if (std::sscanf(message.c_str(), "ping %lld", &t0) == 1)
		{
			char reply[96];
			std::snprintf(reply, sizeof(reply), "pong %lld %lld", t0, (long long)nowMicros());
			m_senderLink->sendMessage(reply);
		}
	};

	callbacks.onKeyframeNeeded= [this] { m_keyframeRequested= true; };
	callbacks.onTargetBitrate= [this](int kbps) { m_targetKbps= kbps; };

	m_startMicros= nowMicros();
	m_senderLink= mikantap::SenderLink::create(std::make_unique<mikantap::RelaySignaling>(m_options.relayUrl),
											   m_options.lobbyCode, settings, std::move(callbacks));

	if (!waitForConnection(k_connectTimeoutSeconds))
	{
		logLine("the link did not connect: %s", m_senderLink->getStats().endReason.c_str());
		return 1;
	}

	logLine("connected: %s", describePath(m_senderLink->getStats()).c_str());

	sendFrames();
	m_senderLink->close();
	return 0;
}

void PeerSession::sendFrames()
{
	using clock= std::chrono::steady_clock;

	logLine("send: %s %d kbps at %d fps, %s", m_options.adapt ? "adapting, starting at" : "fixed at",
			m_targetKbps.load(), m_options.fps,
			m_options.keyframeInterval > 0 ? "scheduled keyframes" : "keyframes on request only");

#ifdef MIKANTAP_HAS_CODEC
	std::vector<uint8_t> picture;
	double encodeMsTotal= 0.0;

	if (m_options.useRealVideo)
	{
		std::string error;
		m_encoder= createVideoEncoder(m_options.encoderName, error);

		EncoderSettings settings;
		settings.width= m_options.videoWidth;
		settings.height= m_options.videoHeight;
		settings.fps= m_options.fps;
		settings.bitrateKbps= m_targetKbps.load();
		settings.rateMode= m_options.rateMode;
		settings.bufferFrames= m_options.bufferFrames;
		settings.intraRefreshFrames= m_options.intraRefreshFrames;

		if (!m_encoder || !m_encoder->open(settings, error))
		{
			logLine("send: encoder: %s", error.c_str());
			return;
		}

		logLine("send: %s", m_encoder->describe().c_str());
	}
#else
	if (m_options.useRealVideo)
	{
		logLine("send: real video needs the Windows build");
		return;
	}
#endif

#ifdef _WIN32
	// The default timer granularity would bunch frames together.
	timeBeginPeriod(1);
#endif

	const auto start= clock::now();
	const auto frameInterval= std::chrono::duration<double>(1.0 / double(m_options.fps));

	uint64_t framesSent= 0;
	uint64_t keyframesSent= 0;
	uint64_t bytesSent= 0;
	int rateKbps= m_targetKbps.load();
	auto lastProgress= start;

	// Bytes a synthetic keyframe sent beyond the rate, still to be taken back
	// out of the frames that follow, as an encoder's rate control would.
	double keyframeDebtBytes= 0.0;

	for (uint32_t frameIndex= 0;; frameIndex++)
	{
		const auto due= start + std::chrono::duration_cast<clock::duration>(frameInterval * double(frameIndex));

		if (due - start >= std::chrono::seconds(m_options.seconds))
		{
			break;
		}

		std::this_thread::sleep_until(due);

		{
			std::lock_guard<std::mutex> lock(m_mutex);

			if (m_state != LinkState::connected)
			{
				logLine("send: the link ended early: %s", m_senderLink->getStats().endReason.c_str());
				break;
			}
		}

		rateKbps= m_targetKbps.load();

		bool isKeyframe= frameIndex == 0
						 || (m_options.keyframeInterval > 0 && frameIndex % uint32_t(m_options.keyframeInterval) == 0);

		if (m_keyframeRequested.exchange(false))
		{
			isKeyframe= true;
		}

		size_t frameBytes= 0;

#ifdef MIKANTAP_HAS_CODEC
		if (m_encoder)
		{
			m_encoder->setBitrate(rateKbps);

			if (isKeyframe && frameIndex > 0)
			{
				m_encoder->requestKeyframe();
			}

			generateTestPattern(frameIndex, m_options.videoWidth, m_options.videoHeight, m_options.isAtlas, picture);

			std::vector<EncodedFrame> encoded;
			std::string error;
			const int64_t encodeStart= nowMicros();

			if (!m_encoder->encode(picture.data(), frameIndex, encoded, error))
			{
				logLine("send: encode: %s", error.c_str());
				break;
			}

			encodeMsTotal+= double(nowMicros() - encodeStart) / 1000.0;

			if (encoded.empty())
			{
				continue;
			}

			const EncodedFrame& finished= encoded.back();

			isKeyframe= finished.isKeyframe;
			frameBytes= finished.data.size();
			m_senderLink->sendFrame(finished.data.data(), finished.data.size(), finished.frameIndex, isKeyframe);
		}
		else
#endif
		{
			const SyntheticFrameSizes sizes=
				computeFrameSizes(rateKbps, m_options.fps, m_options.keyframeInterval, m_options.keyframeRatio);

			frameBytes= isKeyframe ? sizes.keyframeBytes : sizes.normalBytes;

			if (m_options.adapt)
			{
				if (isKeyframe)
				{
					keyframeDebtBytes+= double(sizes.keyframeBytes) - double(sizes.normalBytes);
				}
				else
				{
					// Give up to half of each following frame until the keyframe is paid for.
					const double repayment= std::min(keyframeDebtBytes, double(sizes.normalBytes) * 0.5);
					keyframeDebtBytes-= repayment;
					frameBytes-= size_t(repayment);
				}
			}

			const std::vector<uint8_t> frame= buildSyntheticFrame(frameIndex, isKeyframe, frameBytes);
			m_senderLink->sendFrame(frame.data(), frame.size(), frameIndex, isKeyframe);
		}

		framesSent++;
		bytesSent+= frameBytes;
		keyframesSent+= isKeyframe ? 1 : 0;

		if (clock::now() - lastProgress >= std::chrono::seconds(10))
		{
			lastProgress= clock::now();
			logLine("send: %" PRIu64 " frames, %" PRIu64 " keyframes, %" PRIu64 " keyframe requests, now %d kbps",
					framesSent, keyframesSent, m_senderLink->getStats().keyframesRequested, rateKbps);
		}
	}

#ifdef _WIN32
	timeEndPeriod(1);
#endif

	double encodeMsMean= 0.0;

#ifdef MIKANTAP_HAS_CODEC
	encodeMsMean= framesSent > 0 ? encodeMsTotal / double(framesSent) : 0.0;
#endif

	char report[320];
	std::snprintf(report, sizeof(report),
				  "done frames=%" PRIu64 " keyframes=%" PRIu64 " keyframe_requests=%" PRIu64 " payload_bytes=%" PRIu64
				  " final_kbps=%d watchdog_cuts=%" PRIu64 " encode_ms=%.2f",
				  framesSent, keyframesSent, m_senderLink->getStats().keyframesRequested, bytesSent, rateKbps,
				  mikantap::getSenderDiagnostics(*m_senderLink).silenceCuts, encodeMsMean);

	logLine("send: %s", report);
	m_senderLink->sendMessage(report);

	// Leave time for the report and the last frames to arrive.
	std::this_thread::sleep_for(std::chrono::seconds(2));
}

int PeerSession::runReceiver()
{
	const mikantap::LinkSettings settings= makeLinkSettings();
	mikantap::ReceiverLink::Callbacks callbacks;
	mikantap::ReceiverTestHooks hooks;

	hooks.dropPercent= m_options.dropPercent;
	hooks.dropSeed= m_options.dropSeed;
	hooks.linkKbpsSteps= m_options.linkSteps;
	hooks.linkQueueMs= m_options.linkQueueMs;
	hooks.disableRetransmission= m_options.disableRetransmission;

#ifdef MIKANTAP_HAS_CODEC
	if (m_options.useRealVideo)
	{
		std::string error;
		m_pictureChecker=
			std::make_unique<PictureChecker>(m_options.videoWidth, m_options.videoHeight, m_options.isAtlas, m_stats);

		if (!m_pictureChecker->open(error))
		{
			logLine("recv: decoder: %s", error.c_str());
			m_pictureChecker.reset();
		}
	}
#endif

	callbacks.onLobbyReady= [](const std::string& lobbyCode)
	{
		std::printf("\n    LOBBY CODE: %s\n\n", lobbyCode.c_str());
		std::fflush(stdout);
	};

	callbacks.onTapWaiting= [this](const std::string& displayName)
	{
		logLine("link: accepting \"%s\"", displayName.c_str());
		m_receiverLink->accept();
	};

	callbacks.onStateChanged= [this](LinkState state) { handleState(state); };

	callbacks.onMessage= [this](const std::string& message)
	{
		const int64_t receivedMicros= nowMicros();
		long long t0= 0;
		long long senderMicros= 0;

		if (std::sscanf(message.c_str(), "pong %lld %lld", &t0, &senderMicros) == 2)
		{
			m_stats.addPing(t0, senderMicros, receivedMicros);
		}
		else if (message.rfind("done", 0) == 0)
		{
			// Read now, while the stream has only just stopped. A moment later
			// the controller takes the silence for a starved link.
			const std::string rateReport= mikantap::getReceiverDiagnostics(*m_receiverLink).rateReport;

			std::lock_guard<std::mutex> lock(m_mutex);
			m_rateReportAtDone= rateReport;
			m_senderReport= message;
			m_isDone= true;
			m_condition.notify_all();
		}
	};

	callbacks.onFrame= [this](const uint8_t* accessUnit, size_t size, const mikantap::ReceivedFrameInfo& info)
	{ handleFrame(accessUnit, size, info); };

	m_startMicros= nowMicros();
	m_receiverLink= mikantap::ReceiverLink::create(std::make_unique<mikantap::RelaySignaling>(m_options.relayUrl),
												   settings, std::move(callbacks), &hooks);

	if (!waitForConnection(k_waitForTapSeconds))
	{
		logLine("the link did not connect: %s", m_receiverLink->getStats().endReason.c_str());
		return 1;
	}

	const mikantap::LinkStats connectedStats= m_receiverLink->getStats();
	double connectSeconds= 0.0;

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		connectSeconds= double(m_connectedMicros - m_startMicros) / 1e6;
	}

	logLine("connected: %s", describePath(connectedStats).c_str());

	receiveUntilDone();

	const mikantap::ReceiverDiagnostics diagnostics= mikantap::getReceiverDiagnostics(*m_receiverLink);
	const mikantap::LinkStats stats= m_receiverLink->getStats();
	ReceiverStats::RunInfo info;

	info.connectSeconds= connectSeconds;
	info.path= describePath(connectedStats);
	info.rtpPackets= diagnostics.packetsSeenByHooks;
	info.droppedPackets= diagnostics.packetsDroppedByHooks;
	info.reorderedPackets= diagnostics.packetsOutOfOrder;
	info.reorderReport= diagnostics.reorderReport;
	info.pingsSent= m_pingsSent;
	info.linkDroppedPackets= diagnostics.packetsDroppedBySlowLink;
	info.untaggedFrames= diagnostics.framesUntagged;
	info.lateFrames= diagnostics.framesLate;
	info.keyframeRequests= stats.keyframesRequested;
#ifdef MIKANTAP_HAS_CODEC
	info.decoderReport= m_pictureChecker ? m_pictureChecker->report() : "";
#endif

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		info.senderReport= m_senderReport;
		info.rateReport= m_rateReportAtDone.empty() ? diagnostics.rateReport : m_rateReportAtDone;
	}

	m_stats.printSummary(info);

	if (!m_options.timelinePath.empty())
	{
		logLine(mikantap::writeRateTimeline(*m_receiverLink, m_options.timelinePath) ? "timeline: wrote %s"
																					 : "timeline: cannot write %s",
				m_options.timelinePath.c_str());
	}

	if (!m_options.csvPath.empty())
	{
		logLine(m_stats.writeCsv(m_options.csvPath) ? "csv: wrote %s" : "csv: cannot write %s",
				m_options.csvPath.c_str());
	}

	m_receiverLink->close();
	return 0;
}

void PeerSession::handleFrame(const uint8_t* accessUnit, size_t size, const mikantap::ReceivedFrameInfo& info)
{
	const int64_t arrivalMicros= nowMicros();
	bool isComplete= false;

	if (m_options.useRealVideo)
	{
		// An encoder's frame carries no check of its own, so the link's count of
		// damaged frames says whether this one arrived whole. The count moves
		// before the frame is handed over, on the thread that hands it over.
		const uint64_t damagedFrames= mikantap::getReceiverDiagnostics(*m_receiverLink).framesDamaged;

		isComplete= damagedFrames == m_lastDamagedFrames;
		m_lastDamagedFrames= damagedFrames;

#ifdef MIKANTAP_HAS_CODEC
		if (m_pictureChecker)
		{
			m_pictureChecker->push(std::vector<uint8_t>(accessUnit, accessUnit + size), info.frameIndex);
		}
#endif
	}
	else
	{
		isComplete= isSyntheticFrameComplete(accessUnit, size);
	}

	m_stats.addFrame(info, isComplete, size, arrivalMicros);
}

void PeerSession::receiveUntilDone()
{
	using clock= std::chrono::steady_clock;

	const auto deadline= clock::now() + std::chrono::seconds(m_options.seconds + k_receiverGraceSeconds);
	auto lastProgress= clock::now();

	while (clock::now() < deadline)
	{
		{
			std::unique_lock<std::mutex> lock(m_mutex);

			if (m_condition.wait_for(lock, std::chrono::milliseconds(k_pingIntervalMs),
									 [this] { return m_isDone || m_state == LinkState::ended; }))
			{
				break;
			}
		}

		// A ping of the tool's own, ten times a second, whose answer carries
		// the sender's clock. The fastest round trip lines the two clocks up.
		char ping[64];
		std::snprintf(ping, sizeof(ping), "ping %lld", (long long)nowMicros());

		if (m_receiverLink->sendMessage(ping))
		{
			m_pingsSent++;
		}

		if (clock::now() - lastProgress >= std::chrono::seconds(10))
		{
			lastProgress= clock::now();
			logLine("recv: %" PRIu64 " frames so far", m_stats.framesSeen());
		}
	}

	// Let frames still in flight land before the summary.
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
}

int PeerSession::run()
{
	rtc::InitLogger(rtc::LogLevel::Warning);

	return m_options.isHost ? runReceiver() : runSender();
}
