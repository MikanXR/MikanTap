#include "H264Bitstream.h"
#include "VideoCodec.h"
#include "VtCommon.h"

#include <cstring>

#include <memory>
#include <vector>

// The H.264 decoder of VideoToolbox, which runs on the graphics card of an
// Apple silicon Mac. macOS.

namespace mikantap
{
namespace
{
// How many bytes say the length of each NAL unit handed to the decoder
constexpr int k_nalLengthSize= 4;
constexpr uint8_t k_nalAccessUnitDelimiter= 9;

class VtDecoder final : public VideoDecoder
{
public:
	~VtDecoder() override { closeSession(); }

	// The session is made at the first parameter sets, which say the size.
	bool open(std::string& error) override
	{
		(void)error;
		return true;
	}

	bool decode(const uint8_t* accessUnit, size_t size, uint32_t frameIndex, std::vector<DecodedFrame>& finished,
				std::string& error) override
	{
		const NalUnit* sps= nullptr;
		const NalUnit* pps= nullptr;
		const std::vector<NalUnit> units= splitAnnexB(accessUnit, size);

		// The decoder takes each NAL unit behind its length, and the parameter
		// sets apart from the frame.
		m_sample.clear();

		for (const NalUnit& unit : units)
		{
			switch (unit.type())
			{
			case k_nalSps:
				sps= sps != nullptr ? sps : &unit;
				break;
			case k_nalPps:
				pps= pps != nullptr ? pps : &unit;
				break;
			case k_nalAccessUnitDelimiter:
				break;
			default:
				for (int shift= (k_nalLengthSize - 1) * 8; shift >= 0; shift-= 8)
				{
					m_sample.push_back(uint8_t(unit.size >> shift));
				}

				m_sample.insert(m_sample.end(), unit.data, unit.data + unit.size);
				break;
			}
		}

		if (sps != nullptr && pps != nullptr && !openSession(*sps, *pps, error))
		{
			return false;
		}

		// Nothing can be shown ahead of the first keyframe.
		if (!m_session || m_sample.empty())
		{
			return true;
		}

		CfHolder<CMBlockBufferRef> block;
		OSStatus status= CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, m_sample.size(), kCFAllocatorDefault,
														   nullptr, 0, m_sample.size(),
														   kCMBlockBufferAssureMemoryNowFlag, block.put());

		if (status == noErr)
		{
			status= CMBlockBufferReplaceDataBytes(m_sample.data(), block.get(), 0, m_sample.size());
		}

		CfHolder<CMSampleBufferRef> sample;
		const size_t sampleSize= m_sample.size();

		if (status == noErr)
		{
			status= CMSampleBufferCreateReady(nullptr, block.get(), m_format.get(), 1, 0, nullptr, 1, &sampleSize,
											  sample.put());
		}

		if (status != noErr)
		{
			error= vtErrorText("handing a frame to the decoder", status);
			return false;
		}

		m_finished= &finished;
		m_outputError.clear();

		// No flag asks for the picture later, so it is out when this returns.
		VTDecodeInfoFlags info= 0;

		status= VTDecompressionSessionDecodeFrame(m_session.get(), sample.get(), 0, frameIndexToRefCon(frameIndex),
												  &info);
		VTDecompressionSessionWaitForAsynchronousFrames(m_session.get());
		m_finished= nullptr;

		if (status != noErr || !m_outputError.empty())
		{
			error= !m_outputError.empty() ? m_outputError : vtErrorText("decoding", status);
			// A session that refused a frame may refuse every one after it.
			// The next keyframe's parameter sets make another.
			closeSession();
			return false;
		}

		return true;
	}

private:
	// Makes the session for these parameter sets, where they are not the ones
	// the open session was made for.
	bool openSession(const NalUnit& sps, const NalUnit& pps, std::string& error)
	{
		const bool isSame= m_session && m_sps.size() == sps.size && m_pps.size() == pps.size
						   && std::memcmp(m_sps.data(), sps.data, sps.size) == 0
						   && std::memcmp(m_pps.data(), pps.data, pps.size) == 0;

		if (isSame)
		{
			return true;
		}

		closeSession();

		const uint8_t* sets[2]= {sps.data, pps.data};
		const size_t sizes[2]= {sps.size, pps.size};
		OSStatus status= CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, sets, sizes,
																			 k_nalLengthSize, m_format.put());

		if (status != noErr)
		{
			error= vtErrorText("reading the stream's parameter sets", status);
			return false;
		}

		// No picture format is asked for, so the decoder gives its own, which
		// is NV12 for a stream of 8 bits, and changes no value to do it.
		VTDecompressionOutputCallbackRecord callback= {&VtDecoder::onDecoded, this};

		status= VTDecompressionSessionCreate(nullptr, m_format.get(), nullptr, nullptr, &callback, m_session.put());

		if (status != noErr)
		{
			m_format.reset();
			error= vtErrorText("opening the decoder", status);
			return false;
		}

		VTSessionSetProperty(m_session.get(), kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
		m_sps.assign(sps.data, sps.data + sps.size);
		m_pps.assign(pps.data, pps.data + pps.size);
		return true;
	}

	void closeSession()
	{
		if (m_session)
		{
			VTDecompressionSessionInvalidate(m_session.get());
		}

		m_session.reset();
		m_format.reset();
		m_sps.clear();
		m_pps.clear();
	}

	static void onDecoded(void* decoder, void* frameRefCon, OSStatus status, VTDecodeInfoFlags flags,
						  CVImageBufferRef image, CMTime presentationTime, CMTime duration)
	{
		(void)flags;
		(void)presentationTime;
		(void)duration;
		static_cast<VtDecoder*>(decoder)->takePicture(refConToFrameIndex(frameRefCon), status, image);
	}

	// The picture as NV12 with its rows packed
	void takePicture(uint32_t frameIndex, OSStatus status, CVImageBufferRef image)
	{
		if (m_finished == nullptr)
		{
			return;
		}

		if (status != noErr || image == nullptr)
		{
			m_outputError= vtErrorText("decoding", status);
			return;
		}

		const OSType format= CVPixelBufferGetPixelFormatType(image);

		if (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
			&& format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
		{
			m_outputError= "the decoder gave a picture format this build does not read";
			return;
		}

		if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
		{
			m_outputError= "the decoded picture could not be read";
			return;
		}

		DecodedFrame frame;
		const size_t width= CVPixelBufferGetWidth(image);
		const size_t height= CVPixelBufferGetHeight(image);
		const size_t chromaRows= height / 2;

		frame.frameIndex= frameIndex;
		frame.width= int(width);
		frame.height= int(height);
		frame.luma.resize(width * height);
		frame.chroma.resize(width * chromaRows);

		copyPlane(image, 0, frame.luma.data(), width, height);
		copyPlane(image, 1, frame.chroma.data(), width, chromaRows);
		CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);

		m_finished->push_back(std::move(frame));
	}

	static void copyPlane(CVImageBufferRef image, size_t plane, uint8_t* out, size_t rowBytes, size_t rows)
	{
		const auto* source= static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
		const size_t pitch= CVPixelBufferGetBytesPerRowOfPlane(image, plane);

		for (size_t row= 0; row < rows; row++)
		{
			std::memcpy(out + row * rowBytes, source + row * pitch, rowBytes);
		}
	}

	CfHolder<VTDecompressionSessionRef> m_session;
	CfHolder<CMVideoFormatDescriptionRef> m_format;
	// The parameter sets the session was made for
	std::vector<uint8_t> m_sps;
	std::vector<uint8_t> m_pps;
	// The frame being handed over, each NAL unit behind its length
	std::vector<uint8_t> m_sample;
	// Where the pictures of the decode() in progress go, and what went wrong
	std::vector<DecodedFrame>* m_finished= nullptr;
	std::string m_outputError;
};
} // namespace
} // namespace mikantap

std::unique_ptr<VideoDecoder> createVideoDecoder(std::string& error)
{
	(void)error;
	return std::make_unique<mikantap::VtDecoder>();
}
