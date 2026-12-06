#pragma once

#include "Options.h"
#include "Stats.h"
#include "TapLink.h"

#ifdef MIKANTAP_HAS_CODEC
#include "PictureChecker.h"
#include "VideoCodec.h"
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

// One end of a measured run over a link. The host creates the lobby, accepts the
// tap that joins, and measures what it receives. The joiner sends synthetic
// frames or an encoder's, at the rate the link asks for.
class PeerSession
{
public:
	explicit PeerSession(const Options& options);
	~PeerSession();

	// Runs the whole session on the calling thread. Returns a process exit code.
	int run();

private:
	mikantap::LinkSettings makeLinkSettings() const;
	void handleState(mikantap::LinkState state);
	bool waitForConnection(int timeoutSeconds);
	std::string describePath(const mikantap::LinkStats& stats) const;

	int runSender();
	void sendFrames();

	int runReceiver();
	void handleFrame(const uint8_t* accessUnit, size_t size, const mikantap::ReceivedFrameInfo& info);
	void receiveUntilDone();

	const Options m_options;

	std::mutex m_mutex;
	std::condition_variable m_condition;
	mikantap::LinkState m_state= mikantap::LinkState::waiting;
	bool m_isDone= false;
	std::string m_senderReport;
	std::string m_rateReportAtDone;

	int64_t m_startMicros= 0;
	int64_t m_connectedMicros= 0;

	// Sender
	std::unique_ptr<mikantap::SenderLink> m_senderLink;
	std::atomic<bool> m_keyframeRequested{false};
	std::atomic<int> m_targetKbps{0};
#ifdef MIKANTAP_HAS_CODEC
	std::unique_ptr<VideoEncoder> m_encoder;
#endif

	// Receiver
	std::unique_ptr<mikantap::ReceiverLink> m_receiverLink;
	ReceiverStats m_stats;
	uint64_t m_pingsSent= 0;
	// The link's count of damaged frames when the last frame was handed over
	uint64_t m_lastDamagedFrames= 0;
#ifdef MIKANTAP_HAS_CODEC
	std::unique_ptr<PictureChecker> m_pictureChecker;
#endif
};
