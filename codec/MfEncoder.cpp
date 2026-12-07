#include "H264Bitstream.h"
#include "MfCommon.h"
#include "VideoCodec.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace
{
constexpr int k_needInputTimeoutMs= 2000;
constexpr int k_outputWaitMs= 100;

// One Media Foundation H.264 encoder: the Microsoft software one, which is
// synchronous, or a GPU vendor's, which is asynchronous and tells the caller
// through events when it wants a frame and when it has one.
class MfEncoder final : public VideoEncoder
{
public:
	// vendor is empty for the software encoder, else a word to find in a
	// hardware encoder's name.
	explicit MfEncoder(std::string vendor)
		: m_vendor(std::move(vendor))
	{
	}

	~MfEncoder() override
	{
		if (m_transform)
		{
			m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
			m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
		}

		m_codecApi.Reset();
		m_events.Reset();
		m_transform.Reset();

		if (m_activate)
		{
			m_activate->ShutdownObject();
		}
	}

	bool open(const EncoderSettings& settings, std::string& error) override
	{
		m_settings= settings;

		if (!ensureMediaFoundation())
		{
			error= "Media Foundation did not start";
			return false;
		}

		if (!createTransform(error))
		{
			return false;
		}

		// A hardware encoder stays locked until the caller says it knows
		// the asynchronous model.
		ComPtr<IMFAttributes> attributes;

		if (SUCCEEDED(m_transform->GetAttributes(&attributes)) && attributes)
		{
			UINT32 isAsync= 0;

			if (SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync != 0)
			{
				attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
				m_isAsync= true;
			}

			attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
		}

		if (m_isAsync && FAILED(m_transform.As(&m_events)))
		{
			error= "the encoder is asynchronous but has no event queue";
			return false;
		}

		m_transform.As(&m_codecApi);

		// Constant bitrate, no frame held back, no scheduled keyframes.
		ULONG rateMode= eAVEncCommonRateControlMode_CBR;

		if (settings.rateMode == "pcvbr")
		{
			rateMode= eAVEncCommonRateControlMode_PeakConstrainedVBR;
		}
		else if (settings.rateMode == "vbr")
		{
			rateMode= eAVEncCommonRateControlMode_UnconstrainedVBR;
		}
		else if (settings.rateMode == "lowdelay")
		{
			rateMode= eAVEncCommonRateControlMode_LowDelayVBR;
		}

		setControl(CODECAPI_AVEncCommonRateControlMode, ("rate mode " + settings.rateMode).c_str(), rateMode);

		if (settings.rateMode == "pcvbr")
		{
			setControl(CODECAPI_AVEncCommonMaxBitRate, "max bitrate", ULONG(settings.bitrateKbps) * 1000);
		}
		setControl(CODECAPI_AVEncCommonMeanBitRate, "mean bitrate", ULONG(settings.bitrateKbps) * 1000);
		setControlBool(CODECAPI_AVLowLatencyMode, "low latency mode", true);
		setControl(CODECAPI_AVEncMPVDefaultBPictureCount, "B picture count", 0);
		setControl(CODECAPI_AVEncMPVGOPSize, "keyframe spacing", 0x7FFFFFFF);

		if (settings.bufferFrames > 0)
		{
			// The buffer size is in bytes for H.264.
			const ULONG bytes=
				ULONG(settings.bitrateKbps) * 1000 / 8 * ULONG(settings.bufferFrames) / ULONG(settings.fps);
			setControl(CODECAPI_AVEncCommonBufferSize, "rate buffer size", bytes);
		}

		if (settings.intraRefreshFrames > 0)
		{
			setControl(CODECAPI_AVEncVideoGradualIntraRefresh, "gradual intra refresh",
					   ULONG(settings.intraRefreshFrames));
		}

		// Controls left as the encoder has them. Only whether it has them is recorded.
		noteSupport(CODECAPI_AVEncVideoForceKeyFrame, "force keyframe");
		noteSupport(CODECAPI_AVEncVideoMaxQP, "max QP");
		noteSupport(CODECAPI_AVEncVideoMinQP, "min QP");
		noteSupport(CODECAPI_AVEncSliceControlMode, "slice control");
		noteSupport(CODECAPI_AVEncVideoLTRBufferControl, "long-term reference");
		noteSupport(CODECAPI_AVEncVideoMaxNumRefFrame, "max reference frames");

		if (!setTypes(error))
		{
			return false;
		}

		m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
		m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
		m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
		return true;
	}

	void setBitrate(int kbps) override
	{
		if (!m_codecApi || kbps == m_settings.bitrateKbps)
		{
			return;
		}

		m_settings.bitrateKbps= kbps;

		VARIANT value;
		VariantInit(&value);
		value.vt= VT_UI4;
		value.ulVal= ULONG(kbps) * 1000;

		if (FAILED(m_codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &value)))
		{
			m_rateChangesRefused++;
		}

		if (m_settings.rateMode == "pcvbr")
		{
			m_codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &value);
		}

		if (m_settings.bufferFrames > 0)
		{
			value.ulVal= ULONG(kbps) * 1000 / 8 * ULONG(m_settings.bufferFrames) / ULONG(m_settings.fps);
			m_codecApi->SetValue(&CODECAPI_AVEncCommonBufferSize, &value);
		}
	}

	void requestKeyframe() override { m_wantsKeyframe= true; }

	bool encode(const uint8_t* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
				std::string& error) override
	{
		const size_t before= finished.size();

		if (m_isAsync && !waitForNeedInput(finished, error))
		{
			return false;
		}

		if (m_wantsKeyframe && m_codecApi)
		{
			VARIANT value;
			VariantInit(&value);
			value.vt= VT_UI4;
			value.ulVal= 1;
			m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &value);
			m_wantsKeyframe= false;
		}

		const DWORD bytes= DWORD(size_t(m_settings.width) * size_t(m_settings.height) * 3 / 2);
		ComPtr<IMFMediaBuffer> buffer;
		ComPtr<IMFSample> sample;
		BYTE* destination= nullptr;

		if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&destination, nullptr, nullptr)))
		{
			error= "could not allocate an input frame";
			return false;
		}

		std::memcpy(destination, nv12, bytes);
		buffer->Unlock();
		buffer->SetCurrentLength(bytes);

		MFCreateSample(&sample);
		sample->AddBuffer(buffer.Get());
		sample->SetSampleTime(frameTime(frameIndex, m_settings.fps));
		sample->SetSampleDuration(10000000LL / m_settings.fps);

		const HRESULT input= m_transform->ProcessInput(0, sample.Get(), 0);

		if (FAILED(input))
		{
			error= hresultText("ProcessInput", input);
			return false;
		}

		if (!m_isAsync)
		{
			return drainOutput(finished, error);
		}

		// Give the encoder a moment to return this frame, so a one-in-one-out
		// encoder is not charged a frame of delay it does not have.
		const auto deadline= std::chrono::steady_clock::now() + std::chrono::milliseconds(k_outputWaitMs);

		while (finished.size() == before && std::chrono::steady_clock::now() < deadline)
		{
			if (!pumpEvents(finished, error))
			{
				return false;
			}

			if (finished.size() == before)
			{
				std::this_thread::yield();
			}
		}

		return true;
	}

	// An encoder can take a rate change and still not follow it, so a count of
	// zero says only that none was turned away.
	std::string describe() const override
	{
		return m_name + " [" + m_controls + ", " + std::to_string(m_rateChangesRefused) + " rate changes refused]";
	}

private:
	bool createTransform(std::string& error)
	{
		if (m_vendor.empty())
		{
			const HRESULT result=
				CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_transform));

			if (FAILED(result))
			{
				error= hresultText("creating the Microsoft H.264 encoder", result);
				return false;
			}

			m_name= "Microsoft software H.264 encoder";
			return true;
		}

		MFT_REGISTER_TYPE_INFO outputType= {MFMediaType_Video, MFVideoFormat_H264};
		IMFActivate** candidates= nullptr;
		UINT32 count= 0;

		MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr,
				  &outputType, &candidates, &count);

		std::string seen;

		for (UINT32 index= 0; index < count; index++)
		{
			WCHAR* wideName= nullptr;
			UINT32 length= 0;
			std::string name;

			if (SUCCEEDED(candidates[index]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &wideName, &length)))
			{
				name= narrow(wideName);
				CoTaskMemFree(wideName);
			}

			seen+= (seen.empty() ? "" : ", ") + name;

			std::string lowered= name;
			std::transform(lowered.begin(), lowered.end(), lowered.begin(),
						   [](unsigned char c) { return char(std::tolower(c)); });

			if (!m_transform && lowered.find(m_vendor) != std::string::npos
				&& SUCCEEDED(candidates[index]->ActivateObject(IID_PPV_ARGS(&m_transform))))
			{
				m_activate= candidates[index];
				m_name= name;
			}
		}

		for (UINT32 index= 0; index < count; index++)
		{
			candidates[index]->Release();
		}

		CoTaskMemFree(candidates);

		if (!m_transform)
		{
			error=
				"no hardware H.264 encoder matching '" + m_vendor + "' (found: " + (seen.empty() ? "none" : seen) + ")";
			return false;
		}

		return true;
	}

	bool setTypes(std::string& error)
	{
		ComPtr<IMFMediaType> outputType;
		MFCreateMediaType(&outputType);
		outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
		outputType->SetUINT32(MF_MT_AVG_BITRATE, UINT32(m_settings.bitrateKbps) * 1000);
		outputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
		outputType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
		MFSetAttributeSize(outputType.Get(), MF_MT_FRAME_SIZE, UINT32(m_settings.width), UINT32(m_settings.height));
		MFSetAttributeRatio(outputType.Get(), MF_MT_FRAME_RATE, UINT32(m_settings.fps), 1);
		MFSetAttributeRatio(outputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

		// The output type goes first: the encoder offers no input type before it.
		HRESULT result= m_transform->SetOutputType(0, outputType.Get(), 0);

		if (FAILED(result))
		{
			error= hresultText("setting the H.264 output type", result);
			return false;
		}

		ComPtr<IMFMediaType> inputType;
		MFCreateMediaType(&inputType);
		inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
		inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
		MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, UINT32(m_settings.width), UINT32(m_settings.height));
		MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, UINT32(m_settings.fps), 1);
		MFSetAttributeRatio(inputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

		result= m_transform->SetInputType(0, inputType.Get(), 0);

		if (FAILED(result))
		{
			error= hresultText("setting the NV12 input type", result);
			return false;
		}

		readSequenceHeader();
		return true;
	}

	// The parameter sets, for a keyframe the encoder sends without them.
	void readSequenceHeader()
	{
		ComPtr<IMFMediaType> current;
		UINT32 size= 0;

		if (SUCCEEDED(m_transform->GetOutputCurrentType(0, &current))
			&& SUCCEEDED(current->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size > 0)
		{
			m_sequenceHeader.resize(size);
			current->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, m_sequenceHeader.data(), size, nullptr);
		}
	}

	void appendControl(const char* name, const char* outcome)
	{
		m_controls+= (m_controls.empty() ? "" : ", ");
		m_controls+= name;
		m_controls+= " ";
		m_controls+= outcome;
	}

	void setControl(const GUID& control, const char* name, ULONG number)
	{
		if (!m_codecApi)
		{
			appendControl(name, "no codec API");
			return;
		}

		VARIANT value;
		VariantInit(&value);
		value.vt= VT_UI4;
		value.ulVal= number;

		const bool isSupported= m_codecApi->IsSupported(&control) == S_OK;
		const HRESULT result= m_codecApi->SetValue(&control, &value);
		appendControl(name, SUCCEEDED(result) ? "set" : (isSupported ? "refused" : "unsupported"));
	}

	void setControlBool(const GUID& control, const char* name, bool flag)
	{
		if (!m_codecApi)
		{
			appendControl(name, "no codec API");
			return;
		}

		VARIANT value;
		VariantInit(&value);
		value.vt= VT_BOOL;
		value.boolVal= flag ? VARIANT_TRUE : VARIANT_FALSE;

		const bool isSupported= m_codecApi->IsSupported(&control) == S_OK;
		const HRESULT result= m_codecApi->SetValue(&control, &value);
		appendControl(name, SUCCEEDED(result) ? "set" : (isSupported ? "refused" : "unsupported"));
	}

	void noteSupport(const GUID& control, const char* name)
	{
		if (m_codecApi)
		{
			appendControl(name, m_codecApi->IsSupported(&control) == S_OK ? "supported" : "unsupported");
		}
	}

	bool waitForNeedInput(std::vector<EncodedFrame>& finished, std::string& error)
	{
		const auto deadline= std::chrono::steady_clock::now() + std::chrono::milliseconds(k_needInputTimeoutMs);

		while (m_needInput == 0)
		{
			if (!pumpEvents(finished, error))
			{
				return false;
			}

			if (m_needInput == 0)
			{
				if (std::chrono::steady_clock::now() >= deadline)
				{
					error= "the encoder never asked for a frame";
					return false;
				}

				std::this_thread::yield();
			}
		}

		m_needInput--;
		return true;
	}

	// Takes every event waiting in the encoder's queue.
	bool pumpEvents(std::vector<EncodedFrame>& finished, std::string& error)
	{
		while (true)
		{
			ComPtr<IMFMediaEvent> event;

			if (m_events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event) != S_OK)
			{
				return true;
			}

			MediaEventType type= MEUnknown;
			event->GetType(&type);

			if (type == METransformNeedInput)
			{
				m_needInput++;
			}
			else if (type == METransformHaveOutput)
			{
				if (!takeOutput(finished, error))
				{
					return false;
				}
			}
		}
	}

	bool drainOutput(std::vector<EncodedFrame>& finished, std::string& error)
	{
		while (true)
		{
			const size_t before= finished.size();

			if (!takeOutput(finished, error))
			{
				return false;
			}

			if (finished.size() == before)
			{
				return true;
			}
		}
	}

	// Asks for one encoded frame. Leaves finished untouched when none is ready.
	bool takeOutput(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MFT_OUTPUT_STREAM_INFO streamInfo= {};
		m_transform->GetOutputStreamInfo(0, &streamInfo);

		const bool providesSamples=
			(streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

		MFT_OUTPUT_DATA_BUFFER output= {};
		ComPtr<IMFSample> ownSample;

		if (!providesSamples)
		{
			ComPtr<IMFMediaBuffer> buffer;
			const DWORD size= std::max<DWORD>(streamInfo.cbSize, DWORD(m_settings.width) * DWORD(m_settings.height));

			MFCreateMemoryBuffer(size, &buffer);
			MFCreateSample(&ownSample);
			ownSample->AddBuffer(buffer.Get());
			output.pSample= ownSample.Get();
		}

		DWORD status= 0;
		const HRESULT result= m_transform->ProcessOutput(0, 1, &output, &status);

		ComPtr<IMFSample> sample;

		if (providesSamples)
		{
			sample.Attach(output.pSample);
		}
		else
		{
			sample= ownSample;
		}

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
			ComPtr<IMFMediaType> type;

			if (SUCCEEDED(m_transform->GetOutputAvailableType(0, 0, &type)))
			{
				m_transform->SetOutputType(0, type.Get(), 0);
				readSequenceHeader();
			}

			return true;
		}

		if (FAILED(result))
		{
			error= hresultText("ProcessOutput", result);
			return false;
		}

		if (!sample)
		{
			return true;
		}

		ComPtr<IMFMediaBuffer> buffer;
		BYTE* bytes= nullptr;
		DWORD length= 0;

		if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&bytes, nullptr, &length)))
		{
			error= "could not read an encoded frame";
			return false;
		}

		EncodedFrame frame;
		frame.data.assign(bytes, bytes + length);
		buffer->Unlock();

		LONGLONG time= 0;
		sample->GetSampleTime(&time);
		frame.frameIndex= frameIndexOfTime(time, m_settings.fps);

		const AccessUnitInfo info= inspectAccessUnit(frame.data);
		frame.isKeyframe= info.hasIdr;

		if (info.hasIdr && !info.hasSps && !m_sequenceHeader.empty())
		{
			frame.data.insert(frame.data.begin(), m_sequenceHeader.begin(), m_sequenceHeader.end());
		}

		finished.push_back(std::move(frame));
		return true;
	}

	const std::string m_vendor;
	EncoderSettings m_settings;

	ComPtr<IMFActivate> m_activate;
	ComPtr<IMFTransform> m_transform;
	ComPtr<IMFMediaEventGenerator> m_events;
	ComPtr<ICodecAPI> m_codecApi;

	bool m_isAsync= false;
	int m_needInput= 0;
	bool m_wantsKeyframe= false;
	std::vector<uint8_t> m_sequenceHeader;

	std::string m_name;
	std::string m_controls;
	int m_rateChangesRefused= 0;
};
} // namespace

std::unique_ptr<VideoEncoder> createNvencEncoder(std::string& error);

std::unique_ptr<VideoEncoder> createVideoEncoder(const std::string& name, std::string& error)
{
	if (name == "mf-soft")
	{
		return std::make_unique<MfEncoder>("");
	}

	if (name == "mf-nvidia")
	{
		return std::make_unique<MfEncoder>("nvidia");
	}

	if (name == "mf-amd")
	{
		return std::make_unique<MfEncoder>("amd");
	}

	if (name == "mf-intel")
	{
		return std::make_unique<MfEncoder>("intel");
	}

	if (name == "nvenc")
	{
		return createNvencEncoder(error);
	}

	error= "unknown encoder '" + name + "'";
	return nullptr;
}
