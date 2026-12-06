#include "PictureChecker.h"

#include "Log.h"
#include "TestPattern.h"

#include <cstdio>

namespace
{
constexpr size_t k_maxBacklogFrames= 30;
}

PictureChecker::PictureChecker(int width, int height, bool isAtlas, ReceiverStats& stats)
	: m_width(width)
	, m_height(height)
	, m_isAtlas(isAtlas)
	, m_stats(stats)
{
}

PictureChecker::~PictureChecker()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_isStopping= true;
	}

	m_condition.notify_all();

	if (m_thread.joinable())
	{
		m_thread.join();
	}
}

bool PictureChecker::open(std::string& error)
{
	m_decoder= createVideoDecoder(error);

	if (!m_decoder)
	{
		return false;
	}

	// The decoder is opened and used on the worker thread alone.
	m_thread= std::thread([this] { run(); });
	return true;
}

void PictureChecker::push(std::vector<uint8_t> accessUnit, uint32_t frameIndex)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		if (m_pending.size() >= k_maxBacklogFrames)
		{
			m_pending.pop_front();
			m_backlogDrops++;
		}

		m_pending.push_back(Pending{std::move(accessUnit), frameIndex});
	}

	m_condition.notify_one();
}

void PictureChecker::run()
{
	std::string error;

	if (!m_decoder->open(error))
	{
		logLine("decode: %s", error.c_str());
		return;
	}

	std::vector<uint8_t> expected;

	while (true)
	{
		Pending pending;

		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_condition.wait(lock, [this] { return m_isStopping || !m_pending.empty(); });

			if (m_isStopping)
			{
				return;
			}

			pending= std::move(m_pending.front());
			m_pending.pop_front();
		}

		std::vector<DecodedFrame> decoded;
		const int64_t decodeStart= nowMicros();

		if (!m_decoder->decode(pending.accessUnit.data(), pending.accessUnit.size(), pending.frameIndex, decoded,
							   error))
		{
			// A damaged frame can be refused. The stream carries on.
			std::lock_guard<std::mutex> lock(m_mutex);
			m_decodeErrors++;
			continue;
		}

		const double decodeMs= double(nowMicros() - decodeStart) / 1000.0;

		for (const DecodedFrame& picture : decoded)
		{
			if (picture.width != m_width || picture.height != m_height)
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_otherSizePictures++;
				continue;
			}

			generateTestPattern(picture.frameIndex, m_width, m_height, m_isAtlas, expected);

			m_stats.addPicture(
				picture.frameIndex,
				lumaPsnr(expected.data(), m_width, picture.luma.data(), picture.width, picture.width, picture.height),
				decodeMs);
		}
	}
}

std::string PictureChecker::report() const
{
	std::lock_guard<std::mutex> lock(m_mutex);

	char text[160];
	std::snprintf(text, sizeof(text),
				  "%llu frames refused by the decoder, %llu dropped from the backlog, %llu of another size",
				  (unsigned long long)m_decodeErrors, (unsigned long long)m_backlogDrops,
				  (unsigned long long)m_otherSizePictures);
	return text;
}
