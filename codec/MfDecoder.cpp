#include "MfCommon.h"
#include "VideoCodec.h"

#include <algorithm>
#include <cstring>

namespace
{
// The frame rate only turns sample times back into frame indices. Any value
// works as long as both directions use the same one.
constexpr int k_timeBaseFps= 60;

// The Microsoft H.264 decoder, in software, with frame reordering delay off.
class MfDecoder final : public VideoDecoder
{
public:
	~MfDecoder() override
	{
		if (m_transform)
		{
			m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
		}
	}

	bool open(std::string& error) override
	{
		if (!ensureMediaFoundation())
		{
			error= "Media Foundation did not start";
			return false;
		}

		HRESULT result=
			CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_transform));

		if (FAILED(result))
		{
			error= hresultText("creating the Microsoft H.264 decoder", result);
			return false;
		}

		// On this decoder the low latency flag is an integer, not a boolean.
		ComPtr<ICodecAPI> codecApi;

		if (SUCCEEDED(m_transform.As(&codecApi)))
		{
			VARIANT value;
			VariantInit(&value);
			value.vt= VT_UI4;
			value.ulVal= 1;
			codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &value);
		}

		ComPtr<IMFMediaType> inputType;
		MFCreateMediaType(&inputType);
		inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
		inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

		result= m_transform->SetInputType(0, inputType.Get(), 0);

		if (FAILED(result))
		{
			error= hresultText("setting the H.264 input type", result);
			return false;
		}

		if (!chooseOutputType(error))
		{
			return false;
		}

		m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
		m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
		return true;
	}

	bool decode(const uint8_t* accessUnit, size_t size, uint32_t frameIndex, std::vector<DecodedFrame>& finished,
				std::string& error) override
	{
		ComPtr<IMFMediaBuffer> buffer;
		ComPtr<IMFSample> sample;
		BYTE* destination= nullptr;

		if (FAILED(MFCreateMemoryBuffer(DWORD(size), &buffer)) || FAILED(buffer->Lock(&destination, nullptr, nullptr)))
		{
			error= "could not allocate a decoder input buffer";
			return false;
		}

		std::memcpy(destination, accessUnit, size);
		buffer->Unlock();
		buffer->SetCurrentLength(DWORD(size));

		MFCreateSample(&sample);
		sample->AddBuffer(buffer.Get());
		sample->SetSampleTime(frameTime(frameIndex, k_timeBaseFps));
		sample->SetSampleDuration(10000000LL / k_timeBaseFps);

		HRESULT result= m_transform->ProcessInput(0, sample.Get(), 0);

		if (result == MF_E_NOTACCEPTING)
		{
			// The decoder is full. Take what it has, then offer the frame again.
			if (!drain(finished, error))
			{
				return false;
			}

			result= m_transform->ProcessInput(0, sample.Get(), 0);
		}

		if (FAILED(result))
		{
			error= hresultText("decoder ProcessInput", result);
			return false;
		}

		return drain(finished, error);
	}

private:
	bool chooseOutputType(std::string& error)
	{
		for (DWORD index= 0;; index++)
		{
			ComPtr<IMFMediaType> type;

			if (FAILED(m_transform->GetOutputAvailableType(0, index, &type)))
			{
				break;
			}

			GUID subtype= {};
			type->GetGUID(MF_MT_SUBTYPE, &subtype);

			if (subtype != MFVideoFormat_NV12)
			{
				continue;
			}

			if (FAILED(m_transform->SetOutputType(0, type.Get(), 0)))
			{
				continue;
			}

			UINT32 width= 0;
			UINT32 height= 0;
			MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);

			// The coded picture is a whole number of 16 pixel blocks, so it
			// can be taller than the picture shown. The aperture is the part
			// that was encoded.
			m_width= int(width);
			m_height= int(height);
			m_codedHeight= int(height);

			MFVideoArea aperture= {};

			if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&aperture),
										sizeof(aperture), nullptr))
				&& aperture.Area.cx > 0 && aperture.Area.cy > 0)
			{
				m_width= int(aperture.Area.cx);
				m_height= int(aperture.Area.cy);
			}

			m_stride= int(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, width));
			return true;
		}

		// Before the first parameter sets arrive the decoder may offer nothing.
		// The stream change that follows them comes back through here.
		m_width= 0;
		(void)error;
		return true;
	}

	bool drain(std::vector<DecodedFrame>& finished, std::string& error)
	{
		while (true)
		{
			MFT_OUTPUT_STREAM_INFO streamInfo= {};
			m_transform->GetOutputStreamInfo(0, &streamInfo);

			ComPtr<IMFMediaBuffer> buffer;
			ComPtr<IMFSample> sample;
			MFCreateMemoryBuffer(std::max<DWORD>(streamInfo.cbSize, 1), &buffer);
			MFCreateSample(&sample);
			sample->AddBuffer(buffer.Get());

			MFT_OUTPUT_DATA_BUFFER output= {};
			output.pSample= sample.Get();
			DWORD status= 0;

			const HRESULT result= m_transform->ProcessOutput(0, 1, &output, &status);

			if (output.pEvents != nullptr)
			{
				output.pEvents->Release();
			}

			if (result == MF_E_TRANSFORM_NEED_MORE_INPUT)
			{
				return true;
			}

			if (result == MF_E_TRANSFORM_STREAM_CHANGE)
			{
				if (!chooseOutputType(error))
				{
					return false;
				}

				continue;
			}

			if (FAILED(result))
			{
				error= hresultText("decoder ProcessOutput", result);
				return false;
			}

			BYTE* bytes= nullptr;
			DWORD length= 0;

			if (m_width == 0 || FAILED(buffer->Lock(&bytes, nullptr, &length)))
			{
				continue;
			}

			DecodedFrame frame;
			LONGLONG time= 0;
			sample->GetSampleTime(&time);
			frame.frameIndex= frameIndexOfTime(time, k_timeBaseFps);
			frame.width= m_width;
			frame.height= m_height;
			frame.luma.resize(size_t(m_width) * size_t(m_height));

			// The chroma plane starts after every coded luma row, shown or not.
			const int chromaRows= m_height / 2;
			const size_t chromaStart= size_t(m_stride) * size_t(m_codedHeight);

			frame.chroma.resize(size_t(m_width) * size_t(chromaRows));

			if (size_t(length) >= chromaStart + size_t(m_stride) * size_t(chromaRows))
			{
				for (int row= 0; row < m_height; row++)
				{
					std::memcpy(frame.luma.data() + size_t(row) * m_width, bytes + size_t(row) * m_stride,
								size_t(m_width));
				}

				for (int row= 0; row < chromaRows; row++)
				{
					std::memcpy(frame.chroma.data() + size_t(row) * m_width,
								bytes + chromaStart + size_t(row) * m_stride, size_t(m_width));
				}

				finished.push_back(std::move(frame));
			}

			buffer->Unlock();
		}
	}

	ComPtr<IMFTransform> m_transform;
	int m_width= 0;
	int m_height= 0;
	// The rows the buffer holds, which can be more than the rows shown
	int m_codedHeight= 0;
	int m_stride= 0;
};
} // namespace

std::unique_ptr<VideoDecoder> createVideoDecoder(std::string& error)
{
	(void)error;
	return std::make_unique<MfDecoder>();
}
