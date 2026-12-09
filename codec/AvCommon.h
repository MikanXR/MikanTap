#pragma once

// What the libavcodec encoder and decoder share. Linux.

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>

namespace mikantap
{
inline std::string avErrorText(const char* what, int result)
{
	char text[AV_ERROR_MAX_STRING_SIZE]= {};

	av_strerror(result, text, sizeof(text));
	return std::string(what) + " failed: " + text;
}

// libavcodec and x264 print a report of every stream to the console unless
// told to keep to what went wrong.
inline void quietAvLog() { av_log_set_level(AV_LOG_ERROR); }

// libavcodec orders frames by a time that must rise, and a frame index is the
// caller's to choose. Each frame goes in under a count of this object's and its
// index is looked up when it comes out.
class FrameIndexQueue
{
public:
	int64_t push(uint32_t frameIndex)
	{
		m_waiting.emplace_back(m_nextTime, frameIndex);

		// More than any codec here holds back
		if (m_waiting.size() > 64)
		{
			m_waiting.pop_front();
		}

		return m_nextTime++;
	}

	// The index pushed under this time, and every earlier one is forgotten
	uint32_t take(int64_t time)
	{
		uint32_t frameIndex= 0;

		while (!m_waiting.empty() && m_waiting.front().first <= time)
		{
			frameIndex= m_waiting.front().second;
			m_waiting.pop_front();
		}

		return frameIndex;
	}

private:
	std::deque<std::pair<int64_t, uint32_t>> m_waiting;
	int64_t m_nextTime= 0;
};

struct AvCodecContextDeleter
{
	void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};

struct AvFrameDeleter
{
	void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};

struct AvPacketDeleter
{
	void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};

struct AvBufferDeleter
{
	void operator()(AVBufferRef* buffer) const { av_buffer_unref(&buffer); }
};
} // namespace mikantap
