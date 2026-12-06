#pragma once

#include "TapLink.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Everything the receiver measures about a run. The link decides which frames
// may be shown. This records what it decided, frame by frame, and times the
// stretches in which nothing could be shown.
class ReceiverStats
{
public:
	// The score of one decoded picture against what it should show, in decibels,
	// and how long it took to decode.
	void addPicture(uint32_t frameIndex, double psnr, double decodeMs);

	// One ping round trip. t0 and t1 are this machine's clock at send and at
	// receipt, senderMicros is the other machine's clock when it answered.
	void addPing(int64_t t0, int64_t senderMicros, int64_t t1);

	// Records one frame the link handed over. isComplete says every byte of it
	// arrived.
	void addFrame(const mikantap::ReceivedFrameInfo& info, bool isComplete, size_t bytes, int64_t arrivalMicros);

	uint64_t framesSeen() const;

	struct RunInfo
	{
		double connectSeconds= 0.0;
		std::string path;
		uint64_t rtpPackets= 0;
		uint64_t droppedPackets= 0;
		uint64_t reorderedPackets= 0;
		std::string reorderReport;
		std::string rateReport;
		uint64_t pingsSent= 0;
		uint64_t linkDroppedPackets= 0;
		uint64_t untaggedFrames= 0;
		uint64_t lateFrames= 0;
		uint64_t keyframeRequests= 0;
		std::string senderReport;
		std::string decoderReport;
	};

	void printSummary(const RunInfo& info) const;
	bool writeCsv(const std::string& path) const;

private:
	struct FrameRecord
	{
		uint32_t frameIndex;
		bool isKeyframe;
		bool isComplete;
		// What the link said: this frame may be shown.
		bool isDecodable;
		uint32_t bytes;
		int64_t sendMicros;
		int64_t arrivalMicros;
		// Below zero until the picture has been decoded and scored.
		double psnr= -1.0;
	};

	mutable std::mutex m_mutex;

	std::vector<FrameRecord> m_frames;
	uint64_t m_missingFrames= 0;

	bool m_hasSeenFrame= false;
	uint32_t m_lastFrameIndex= 0;
	std::vector<double> m_decodeMillis;

	bool m_isFrozen= false;
	int64_t m_freezeStartMicros= 0;
	std::vector<double> m_freezeMillis;

	std::vector<double> m_roundTripMillis;
	bool m_hasOffset= false;
	int64_t m_bestRoundTripMicros= 0;
	// The sender's clock minus this machine's clock, from the fastest ping.
	int64_t m_clockOffsetMicros= 0;
};
