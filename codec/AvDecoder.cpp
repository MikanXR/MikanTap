#include "AvCommon.h"
#include "VideoCodec.h"

#include <cstring>

#include <memory>
#include <vector>

// The H.264 decoder of libavcodec, which runs on the processor. Linux.

namespace mikantap
{
namespace
{
class AvDecoder final : public VideoDecoder
{
public:
	bool open(std::string& error) override
	{
		quietAvLog();

		const AVCodec* codec= avcodec_find_decoder(AV_CODEC_ID_H264);

		if (codec == nullptr)
		{
			error= "this libavcodec has no H.264 decoder";
			return false;
		}

		m_context.reset(avcodec_alloc_context3(codec));
		m_packet.reset(av_packet_alloc());
		m_frame.reset(av_frame_alloc());

		if (!m_context || !m_packet || !m_frame)
		{
			error= "out of memory";
			return false;
		}

		// A picture comes out with the frame that completes it. Threads that
		// each take a whole frame would hold that many back.
		m_context->flags|= AV_CODEC_FLAG_LOW_DELAY;
		m_context->thread_type= FF_THREAD_SLICE;
		m_context->thread_count= 0;

		const int result= avcodec_open2(m_context.get(), codec, nullptr);

		if (result < 0)
		{
			error= avErrorText("opening the decoder", result);
			m_context.reset();
			return false;
		}

		return true;
	}

	bool decode(const uint8_t* accessUnit, size_t size, uint32_t frameIndex, std::vector<DecodedFrame>& finished,
				std::string& error) override
	{
		if (!m_context)
		{
			error= "the decoder is not open";
			return false;
		}

		// The decoder reads a little past the end of what it is given.
		m_input.resize(size + AV_INPUT_BUFFER_PADDING_SIZE);
		std::memcpy(m_input.data(), accessUnit, size);
		std::memset(m_input.data() + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

		m_packet->data= m_input.data();
		m_packet->size= int(size);
		m_packet->pts= m_frameIndices.push(frameIndex);
		m_packet->dts= m_packet->pts;

		int result= avcodec_send_packet(m_context.get(), m_packet.get());

		if (result < 0)
		{
			error= avErrorText("decoding", result);
			return false;
		}

		while (true)
		{
			result= avcodec_receive_frame(m_context.get(), m_frame.get());

			if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
			{
				return true;
			}

			if (result < 0)
			{
				error= avErrorText("decoding", result);
				return false;
			}

			DecodedFrame frame;

			if (!copyOut(*m_frame, frame, error))
			{
				av_frame_unref(m_frame.get());
				return false;
			}

			frame.frameIndex= m_frameIndices.take(m_frame->pts);
			finished.push_back(std::move(frame));
			av_frame_unref(m_frame.get());
		}
	}

private:
	// The picture as NV12 with its rows packed
	static bool copyOut(const AVFrame& source, DecodedFrame& frame, std::string& error)
	{
		const int width= source.width;
		const int height= source.height;
		const int chromaRows= height / 2;
		const bool isPlanar= source.format == AV_PIX_FMT_YUV420P || source.format == AV_PIX_FMT_YUVJ420P;

		if (!isPlanar && source.format != AV_PIX_FMT_NV12)
		{
			error= "the decoder gave a picture format this build does not read";
			return false;
		}

		frame.width= width;
		frame.height= height;
		frame.luma.resize(size_t(width) * size_t(height));
		frame.chroma.resize(size_t(width) * size_t(chromaRows));

		for (int row= 0; row < height; row++)
		{
			std::memcpy(frame.luma.data() + size_t(row) * width, source.data[0] + ptrdiff_t(row) * source.linesize[0],
						size_t(width));
		}

		for (int row= 0; row < chromaRows; row++)
		{
			uint8_t* out= frame.chroma.data() + size_t(row) * width;

			if (isPlanar)
			{
				const uint8_t* u= source.data[1] + ptrdiff_t(row) * source.linesize[1];
				const uint8_t* v= source.data[2] + ptrdiff_t(row) * source.linesize[2];

				for (int column= 0; column < width / 2; column++)
				{
					out[column * 2]= u[column];
					out[column * 2 + 1]= v[column];
				}
			}
			else
			{
				std::memcpy(out, source.data[1] + ptrdiff_t(row) * source.linesize[1], size_t(width));
			}
		}

		return true;
	}

	std::unique_ptr<AVCodecContext, AvCodecContextDeleter> m_context;
	std::unique_ptr<AVPacket, AvPacketDeleter> m_packet;
	std::unique_ptr<AVFrame, AvFrameDeleter> m_frame;
	std::vector<uint8_t> m_input;
	FrameIndexQueue m_frameIndices;
};
} // namespace
} // namespace mikantap

std::unique_ptr<VideoDecoder> createVideoDecoder(std::string& error)
{
	(void)error;
	return std::make_unique<mikantap::AvDecoder>();
}
