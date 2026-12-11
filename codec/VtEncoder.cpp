#include "VideoCodec.h"
#include "VtCommon.h"

#include <climits>
#include <cstring>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

// The H.264 encoders of VideoToolbox: the one on the graphics card of an Apple
// silicon Mac, and the one that runs on the processor. macOS.
//
// A frame comes out before encode() returns, since the session is asked to
// finish each frame it is given, or does not come out at all: the card's low
// latency rate control drops the frame after a keyframe, and frames after a
// large cut in the bitrate. Keyframes come only when one is asked for.

namespace mikantap
{
namespace
{
const uint8_t k_startCode[4]= {0, 0, 0, 1};

class VtEncoder final : public VideoEncoder
{
public:
	explicit VtEncoder(bool isHardware)
		: m_isHardware(isHardware)
	{}

	~VtEncoder() override
	{
		if (m_session)
		{
			VTCompressionSessionInvalidate(m_session.get());
		}
	}

	bool open(const EncoderSettings& settings, std::string& error) override
	{
		m_settings= settings;

		if (settings.rateMode != "cbr" && settings.rateMode != "pcvbr" && settings.rateMode != "vbr"
			&& settings.rateMode != "lowdelay")
		{
			error= "this encoder has no rate mode named " + settings.rateMode;
			return false;
		}

		// The frames are NV12 on surfaces the graphics card can read, whether
		// they are filled from memory here or drawn by an atlas pass.
		CfHolder<CFMutableDictionaryRef> surface= makeCfDictionary();
		CfHolder<CFMutableDictionaryRef> source= makeCfDictionary();

		CFDictionarySetValue(source.get(), kCVPixelBufferPixelFormatTypeKey,
							 makeCfNumber(int(k_vtAtlasPixelFormat)).get());
		CFDictionarySetValue(source.get(), kCVPixelBufferWidthKey, makeCfNumber(settings.width).get());
		CFDictionarySetValue(source.get(), kCVPixelBufferHeightKey, makeCfNumber(settings.height).get());
		CFDictionarySetValue(source.get(), kCVPixelBufferIOSurfacePropertiesKey, surface.get());

		// The lowdelay rate mode is the card's low latency rate control, which
		// takes the same time over every frame and drops a frame where that
		// holds the rate. Where the card has none, it is opened without.
		OSStatus status= noErr;

		if (m_isHardware && settings.rateMode == "lowdelay")
		{
			status= createSession(source.get(), true);
			m_isLowLatency= status == noErr;
		}

		if (!m_session)
		{
			status= createSession(source.get(), false);
		}

		if (status != noErr || !m_session)
		{
			error= vtErrorText(m_isHardware ? "opening the graphics card's encoder" : "opening the encoder", status);
			return false;
		}

		VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
		VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
		VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_ProfileLevel,
							 kVTProfileLevel_H264_High_AutoLevel);
		VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_ExpectedFrameRate,
							 makeCfNumber(settings.fps).get());
		// No keyframe by count or by time
		VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_MaxKeyFrameInterval,
							 makeCfNumber(INT_MAX).get());

		if (!applyBitrate(settings.bitrateKbps, error))
		{
			return false;
		}

		status= VTCompressionSessionPrepareToEncodeFrames(m_session.get());

		if (status != noErr)
		{
			error= vtErrorText("preparing the encoder", status);
			return false;
		}

		return true;
	}

	void setBitrate(int kbps) override
	{
		std::string error;

		if (m_session && kbps != m_kbps)
		{
			applyBitrate(kbps, error);
		}
	}

	void requestKeyframe() override { m_isKeyframeWanted= true; }

	bool encode(const uint8_t* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
				std::string& error) override
	{
		if (!m_session)
		{
			error= "the encoder is not open";
			return false;
		}

		CVPixelBufferPoolRef pool= VTCompressionSessionGetPixelBufferPool(m_session.get());
		CfHolder<CVPixelBufferRef> frame;

		if (pool == nullptr || CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, frame.put()) != kCVReturnSuccess)
		{
			error= "the encoder gave no frame to fill";
			return false;
		}

		if (CVPixelBufferLockBaseAddress(frame.get(), 0) != kCVReturnSuccess)
		{
			error= "the encoder's frame could not be filled";
			return false;
		}

		const size_t width= size_t(m_settings.width);
		const size_t height= size_t(m_settings.height);

		fillPlane(frame.get(), 0, nv12, width, height);
		fillPlane(frame.get(), 1, nv12 + width * height, width, height / 2);
		CVPixelBufferUnlockBaseAddress(frame.get(), 0);

		return submit(frame.get(), frameIndex, finished, error);
	}

	bool takesTextures() const override { return m_settings.device != nullptr; }

	// The texture's pointer is the CVPixelBufferRef the atlas was drawn into.
	bool encodeTexture(GpuTexture* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
					   std::string& error) override
	{
		if (!m_session || nv12 == nullptr || nv12->texture == nullptr)
		{
			error= "the encoder was given no frame";
			return false;
		}

		return submit(static_cast<CVPixelBufferRef>(nv12->texture), frameIndex, finished, error);
	}

	std::string describe() const override
	{
		// A session opened as one kind is that kind: neither falls back to the other.
		std::string text=
			m_isHardware ? "VideoToolbox H.264 on the graphics card" : "VideoToolbox H.264 on the processor";

		text+= ", " + m_controls;

		if (m_isLowLatency)
		{
			text+= ", low latency rate control";
		}

		return text;
	}

private:
	OSStatus createSession(CFDictionaryRef source, bool isLowLatency)
	{
		CfHolder<CFMutableDictionaryRef> specification= makeCfDictionary();

		if (m_isHardware)
		{
			CFDictionarySetValue(specification.get(),
								 kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
		}
		else
		{
			CFDictionarySetValue(specification.get(),
								 kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder, kCFBooleanFalse);
		}

		if (isLowLatency)
		{
			CFDictionarySetValue(specification.get(), kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
								 kCFBooleanTrue);
		}

		const OSStatus status=
			VTCompressionSessionCreate(nullptr, m_settings.width, m_settings.height, kCMVideoCodecType_H264,
									   specification.get(), source, nullptr, &VtEncoder::onEncoded, this,
									   m_session.put());

		if (status != noErr)
		{
			m_session.reset();
			return status;
		}

		return noErr;
	}

	// The bitrate, held the way the rate mode asks where the encoder can.
	bool applyBitrate(int kbps, std::string& error)
	{
		const int bitsPerSecond= kbps * 1000;
		const bool isHeld= m_settings.rateMode != "vbr";

		// A constant bitrate is the encoder's own to offer, and not every one
		// does. The low latency rate control is one already.
		if (isHeld && !m_isLowLatency && m_settings.rateMode != "pcvbr" && !m_hasNoConstantBitrate)
		{
			if (VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_ConstantBitRate,
									 makeCfNumber(bitsPerSecond).get())
				== noErr)
			{
				m_controls= "constant bitrate";
				m_kbps= kbps;
				return true;
			}

			m_hasNoConstantBitrate= true;
		}

		const OSStatus status= VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_AverageBitRate,
													makeCfNumber(bitsPerSecond).get());

		if (status != noErr)
		{
			error= vtErrorText("setting the bitrate", status);
			return false;
		}

		m_controls= "average bitrate";

		// A cap on the bytes of any stretch of the stream, a second long unless
		// the settings ask for a shorter one
		if (isHeld && !m_isLowLatency)
		{
			const double seconds= m_settings.bufferFrames > 0 && m_settings.fps > 0
									  ? double(m_settings.bufferFrames) / double(m_settings.fps)
									  : 1.0;
			const CfHolder<CFNumberRef> bytes= makeCfNumber(int(double(bitsPerSecond) / 8.0 * seconds));
			const CfHolder<CFNumberRef> window= makeCfNumber(seconds);
			const void* values[2]= {bytes.get(), window.get()};
			const CfHolder<CFArrayRef> limits(CFArrayCreate(nullptr, values, 2, &kCFTypeArrayCallBacks));

			if (VTSessionSetProperty(m_session.get(), kVTCompressionPropertyKey_DataRateLimits, limits.get())
				== noErr)
			{
				m_controls= "capped bitrate";
			}
		}

		m_kbps= kbps;
		return true;
	}

	static void fillPlane(CVPixelBufferRef frame, size_t plane, const uint8_t* source, size_t rowBytes, size_t rows)
	{
		auto* out= static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(frame, plane));
		const size_t pitch= CVPixelBufferGetBytesPerRowOfPlane(frame, plane);

		for (size_t row= 0; row < rows; row++)
		{
			std::memcpy(out + row * pitch, source + row * rowBytes, rowBytes);
		}
	}

	bool submit(CVPixelBufferRef frame, uint32_t frameIndex, std::vector<EncodedFrame>& finished, std::string& error)
	{
		// The encoder shares a second's bits over the frame rate it was opened
		// at, so each frame is a frame's time after the last, however long it
		// took to come.
		const CMTime time= CMTimeMake(m_framesSubmitted, int32_t(m_settings.fps));
		const CMTime duration= CMTimeMake(1, int32_t(m_settings.fps));
		CfHolder<CFMutableDictionaryRef> options;

		if (m_isKeyframeWanted)
		{
			options= makeCfDictionary();
			CFDictionarySetValue(options.get(), kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue);
		}

		{
			std::lock_guard<std::mutex> lock(m_outputMutex);
			m_outputError.clear();
		}

		OSStatus status= VTCompressionSessionEncodeFrame(m_session.get(), frame, time, duration, options.get(),
														 frameIndexToRefCon(frameIndex), nullptr);

		if (status == noErr)
		{
			m_framesSubmitted++;
			m_isKeyframeWanted= false;
			// Waits for this frame to come out of the encoder.
			status= VTCompressionSessionCompleteFrames(m_session.get(), time);
		}

		std::lock_guard<std::mutex> lock(m_outputMutex);

		for (EncodedFrame& unit : m_output)
		{
			finished.push_back(std::move(unit));
		}

		m_output.clear();

		if (status != noErr || !m_outputError.empty())
		{
			error= !m_outputError.empty() ? m_outputError : vtErrorText("encoding", status);
			return false;
		}

		return true;
	}

	static void onEncoded(void* encoder, void* frameRefCon, OSStatus status, VTEncodeInfoFlags flags,
						  CMSampleBufferRef sample)
	{
		static_cast<VtEncoder*>(encoder)->takeFrame(refConToFrameIndex(frameRefCon), status, flags, sample);
	}

	// The frame as one Annex B access unit. Called on a thread of the
	// session's, inside the wait in submit().
	void takeFrame(uint32_t frameIndex, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
	{
		std::lock_guard<std::mutex> lock(m_outputMutex);

		if (status != noErr)
		{
			m_outputError= vtErrorText("encoding", status);
			return;
		}

		// A frame the encoder chose to drop
		if (sample == nullptr || (flags & kVTEncodeInfo_FrameDropped) != 0)
		{
			return;
		}

		EncodedFrame unit;

		unit.frameIndex= frameIndex;
		unit.isKeyframe= true;

		CFArrayRef attachments= CMSampleBufferGetSampleAttachmentsArray(sample, false);

		if (attachments != nullptr && CFArrayGetCount(attachments) > 0)
		{
			const auto* first= static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
			const auto* isNotSync=
				static_cast<CFBooleanRef>(CFDictionaryGetValue(first, kCMSampleAttachmentKey_NotSync));

			unit.isKeyframe= isNotSync == nullptr || !CFBooleanGetValue(isNotSync);
		}

		CMFormatDescriptionRef format= CMSampleBufferGetFormatDescription(sample);
		size_t setCount= 0;
		int lengthSize= 4;

		if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, nullptr, nullptr, &setCount, &lengthSize)
			!= noErr)
		{
			m_outputError= "the encoder gave no parameter sets";
			return;
		}

		// The parameter sets are kept beside the stream, and a keyframe has to
		// carry them in it.
		for (size_t index= 0; unit.isKeyframe && index < setCount; index++)
		{
			const uint8_t* set= nullptr;
			size_t setSize= 0;

			if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, index, &set, &setSize, nullptr, nullptr)
				== noErr)
			{
				unit.data.insert(unit.data.end(), k_startCode, k_startCode + sizeof(k_startCode));
				unit.data.insert(unit.data.end(), set, set + setSize);
			}
		}

		// Each NAL unit comes behind its length, and goes out behind a start code.
		CMBlockBufferRef block= CMSampleBufferGetDataBuffer(sample);
		const size_t blockSize= block != nullptr ? CMBlockBufferGetDataLength(block) : 0;

		m_block.resize(blockSize);

		if (blockSize == 0 || CMBlockBufferCopyDataBytes(block, 0, blockSize, m_block.data()) != noErr)
		{
			m_outputError= "the encoder gave an empty frame";
			return;
		}

		size_t offset= 0;

		while (offset + size_t(lengthSize) <= blockSize)
		{
			size_t nalSize= 0;

			for (int index= 0; index < lengthSize; index++)
			{
				nalSize= (nalSize << 8) | m_block[offset + size_t(index)];
			}

			offset+= size_t(lengthSize);

			if (nalSize > blockSize - offset)
			{
				m_outputError= "the encoder gave a frame that could not be read";
				return;
			}

			unit.data.insert(unit.data.end(), k_startCode, k_startCode + sizeof(k_startCode));
			unit.data.insert(unit.data.end(), m_block.data() + offset, m_block.data() + offset + nalSize);
			offset+= nalSize;
		}

		m_output.push_back(std::move(unit));
	}

	const bool m_isHardware;
	EncoderSettings m_settings;
	CfHolder<VTCompressionSessionRef> m_session;
	// The card's encoder was opened with its low latency rate control
	bool m_isLowLatency= false;
	// The encoder refused a constant bitrate, so it is not asked again
	bool m_hasNoConstantBitrate= false;
	// How the bitrate is held, for describe()
	std::string m_controls;
	int m_kbps= 0;
	int64_t m_framesSubmitted= 0;
	bool m_isKeyframeWanted= false;

	// What the session's thread hands back to the thread that encodes
	std::mutex m_outputMutex;
	std::vector<EncodedFrame> m_output;
	std::string m_outputError;
	std::vector<uint8_t> m_block;
};
} // namespace
} // namespace mikantap

std::unique_ptr<VideoEncoder> createVideoEncoder(const std::string& name, std::string& error)
{
	if (name == "vt")
	{
		return std::make_unique<mikantap::VtEncoder>(true);
	}

	if (name == "vt-soft")
	{
		return std::make_unique<mikantap::VtEncoder>(false);
	}

	error= "no encoder is named " + name;
	return nullptr;
}
