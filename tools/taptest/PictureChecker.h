#pragma once

#include "Stats.h"
#include "VideoCodec.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Decodes received video on its own thread and scores each picture against the
// test pattern frame it should be. The track's thread only hands frames over, so
// decoding never holds up the transport being measured.
class PictureChecker
{
public:
	PictureChecker(int width, int height, bool isAtlas, ReceiverStats& stats);
	~PictureChecker();

	bool open(std::string& error);

	// Takes one received access unit. Frames beyond a short backlog are dropped
	// and counted, so a slow decoder shows up in the report and not as a stall.
	void push(std::vector<uint8_t> accessUnit, uint32_t frameIndex);

	std::string report() const;

private:
	struct Pending
	{
		std::vector<uint8_t> accessUnit;
		uint32_t frameIndex= 0;
	};

	void run();

	const int m_width;
	const int m_height;
	const bool m_isAtlas;
	ReceiverStats& m_stats;

	std::unique_ptr<VideoDecoder> m_decoder;
	std::thread m_thread;

	mutable std::mutex m_mutex;
	std::condition_variable m_condition;
	std::deque<Pending> m_pending;
	bool m_isStopping= false;
	uint64_t m_backlogDrops= 0;
	uint64_t m_decodeErrors= 0;
	uint64_t m_otherSizePictures= 0;
};
