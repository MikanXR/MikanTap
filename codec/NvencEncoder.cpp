#include "H264Bitstream.h"
#include "VideoCodec.h"

// NVIDIA's encoder through its own API. It needs nvEncodeAPI.h from the
// nv-codec-headers project in deps/nvenc. Without the header this file builds to
// a stub that says so. The encoder itself comes with the NVIDIA driver:
// nvEncodeAPI64.dll on Windows and libnvidia-encode.so.1 on Linux. On Windows
// the session is opened on a Direct3D 11 device. On Linux it is opened on the
// caller's OpenGL context when that is on the NVIDIA card, so the encoder reads
// the caller's textures, and otherwise on a CUDA context, which the driver's
// libcuda.so.1 makes with no CUDA toolkit installed.

#if __has_include(<nvEncodeAPI.h>)

#ifdef _WIN32
#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#else
#include "GlCommon.h"
#include "GpuAtlas.h"

#include <dlfcn.h>
#endif

#include <nvEncodeAPI.h>

#include <cstdio>
#include <cstring>

namespace
{
#ifdef _WIN32
using Microsoft::WRL::ComPtr;

constexpr UINT k_nvidiaVendorId= 0x10DE;

// Direct3D has no context to make current.
struct DeviceScope
{
	explicit DeviceScope(const ComPtr<ID3D11Device>&) {}
};
#else
// The few CUDA calls that make a context for the encoder, from the driver's
// own library
struct Cuda
{
	using Context= void*;

	void* library= nullptr;
	int (*init)(unsigned int)= nullptr;
	int (*deviceGet)(int*, int)= nullptr;
	int (*contextCreate)(Context*, unsigned int, int)= nullptr;
	int (*contextDestroy)(Context)= nullptr;
	int (*contextPush)(Context)= nullptr;
	int (*contextPop)(Context*)= nullptr;
	Context context= nullptr;

	template <typename Function>
	bool find(Function& function, const char* name)
	{
		function= reinterpret_cast<Function>(dlsym(library, name));
		return function != nullptr;
	}

	bool open(std::string& error)
	{
		library= dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);

		if (library == nullptr || !find(init, "cuInit") || !find(deviceGet, "cuDeviceGet")
			|| !find(contextCreate, "cuCtxCreate_v2") || !find(contextDestroy, "cuCtxDestroy_v2")
			|| !find(contextPush, "cuCtxPushCurrent_v2") || !find(contextPop, "cuCtxPopCurrent_v2"))
		{
			error= "libcuda.so.1 is not on this machine (no NVIDIA driver)";
			return false;
		}

		int device= 0;
		Context unused= nullptr;

		if (init(0) != 0 || deviceGet(&device, 0) != 0 || contextCreate(&context, 0, device) != 0)
		{
			context= nullptr;
			error= "no NVIDIA graphics card would make a CUDA context";
			return false;
		}

		// Making it left it current here. It is made current around each use.
		contextPop(&unused);
		return true;
	}

	void close()
	{
		if (context != nullptr)
		{
			contextDestroy(context);
			context= nullptr;
		}

		if (library != nullptr)
		{
			dlclose(library);
			library= nullptr;
		}
	}
};

// What a session is opened on: the caller's OpenGL context, or a CUDA context
// of the encoder's own
struct LinuxDevice
{
	mikantap::GpuContext* gl= nullptr;
	Cuda cuda;
};

// Makes the encoder's context current for as long as this lives
struct DeviceScope
{
	explicit DeviceScope(const LinuxDevice& device)
		: m_device(device)
	{
		if (m_device.gl != nullptr)
		{
			m_device.gl->enter();
		}
		else if (m_device.cuda.context != nullptr)
		{
			m_device.cuda.contextPush(m_device.cuda.context);
		}
	}

	~DeviceScope()
	{
		Cuda::Context unused= nullptr;

		if (m_device.gl != nullptr)
		{
			m_device.gl->leave();
		}
		else if (m_device.cuda.context != nullptr)
		{
			m_device.cuda.contextPop(&unused);
		}
	}

	const LinuxDevice& m_device;
};

constexpr uint32_t k_nvidiaVendorId= 0x10DE;
#endif

class NvencEncoder final : public VideoEncoder
{
public:
	~NvencEncoder() override
	{
		if (m_encoder != nullptr)
		{
			const DeviceScope scope(m_device);

			unregisterTexture();

			if (m_inputBuffer != nullptr)
			{
				m_api.nvEncDestroyInputBuffer(m_encoder, m_inputBuffer);
			}

			if (m_outputBuffer != nullptr)
			{
				m_api.nvEncDestroyBitstreamBuffer(m_encoder, m_outputBuffer);
			}

			m_api.nvEncDestroyEncoder(m_encoder);

#ifndef _WIN32
			glDeleteTextures(1, &m_ownTexture.name);
#endif
		}

#ifdef _WIN32
		if (m_library != nullptr)
		{
			FreeLibrary(m_library);
		}
#else
		m_device.cuda.close();

		if (m_library != nullptr)
		{
			dlclose(m_library);
		}
#endif
	}

	bool open(const EncoderSettings& settings, std::string& error) override
	{
		m_settings= settings;

		using CreateInstance= NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

#ifdef _WIN32
		m_library= LoadLibraryA("nvEncodeAPI64.dll");

		if (m_library == nullptr)
		{
			error= "nvEncodeAPI64.dll is not on this machine (no NVIDIA driver)";
			return false;
		}

		const auto createInstance=
			reinterpret_cast<CreateInstance>(GetProcAddress(m_library, "NvEncodeAPICreateInstance"));
#else
		m_library= dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);

		if (m_library == nullptr)
		{
			error= "libnvidia-encode.so.1 is not on this machine (no NVIDIA driver)";
			return false;
		}

		const auto createInstance= reinterpret_cast<CreateInstance>(dlsym(m_library, "NvEncodeAPICreateInstance"));
#endif

		m_api= {};
		m_api.version= NV_ENCODE_API_FUNCTION_LIST_VER;

		if (createInstance == nullptr || createInstance(&m_api) != NV_ENC_SUCCESS)
		{
			error= "the NVIDIA encoder API would not start (driver older than the header)";
			return false;
		}

		NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session= {};
		session.version= NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
		session.apiVersion= NVENCAPI_VERSION;

#ifdef _WIN32
		// A device of the caller's is where its textures are. It has to be on
		// the NVIDIA card, which opening the session on it finds out.
		if (settings.device != nullptr)
		{
			m_device= settings.device;
			m_takesTextures= true;
		}
		else if (!createDevice(error))
		{
			return false;
		}

		session.device= m_device.Get();
		session.deviceType= NV_ENC_DEVICE_TYPE_DIRECTX;
#else
		// An OpenGL context of the caller's is where its textures are. The
		// session opens on it when it is on the NVIDIA card. On any other
		// card, or where the driver refuses, the encoder makes a context of
		// its own and takes its frames from memory.
		if (settings.device != nullptr && settings.device->getVendorId() == k_nvidiaVendorId)
		{
			m_device.gl= settings.device;

			const DeviceScope scope(m_device);

			session.device= nullptr;
			session.deviceType= NV_ENC_DEVICE_TYPE_OPENGL;

			if (m_api.nvEncOpenEncodeSessionEx(&session, &m_encoder) == NV_ENC_SUCCESS)
			{
				m_takesTextures= true;
			}
			else
			{
				// A session that failed to open is still the caller's to destroy.
				if (m_encoder != nullptr)
				{
					m_api.nvEncDestroyEncoder(m_encoder);
				}

				m_encoder= nullptr;
			}
		}

		if (!m_takesTextures)
		{
			m_device.gl= nullptr;

			if (!m_device.cuda.open(error))
			{
				return false;
			}

			session.device= m_device.cuda.context;
			session.deviceType= NV_ENC_DEVICE_TYPE_CUDA;
		}
#endif

		const DeviceScope scope(m_device);

		if (m_encoder == nullptr
			&& !check(m_api.nvEncOpenEncodeSessionEx(&session, &m_encoder), "opening an encode session", error))
		{
			m_encoder= nullptr;
			return false;
		}

		// Start from NVIDIA's ultra low latency tuning, then set what matters here.
		NV_ENC_PRESET_CONFIG preset= {};
		preset.version= NV_ENC_PRESET_CONFIG_VER;
		preset.presetCfg.version= NV_ENC_CONFIG_VER;

		if (!check(m_api.nvEncGetEncodePresetConfigEx(m_encoder, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P3_GUID,
													  NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset),
				   "reading the preset", error))
		{
			return false;
		}

		m_config= preset.presetCfg;
		m_config.version= NV_ENC_CONFIG_VER;
		m_config.gopLength= NVENC_INFINITE_GOPLENGTH;
		m_config.frameIntervalP= 1;
		m_config.rcParams.rateControlMode= NV_ENC_PARAMS_RC_CBR;
		m_config.rcParams.zeroReorderDelay= 1;
		applyBitrate(settings.bitrateKbps);

		NV_ENC_CONFIG_H264& h264= m_config.encodeCodecConfig.h264Config;
		h264.idrPeriod= NVENC_INFINITE_GOPLENGTH;
		h264.repeatSPSPPS= 1;

		if (settings.intraRefreshFrames > 1)
		{
			// A band of intra blocks sweeps the picture once per period, so a
			// damaged picture is whole again without any keyframe.
			h264.enableIntraRefresh= 1;
			h264.intraRefreshPeriod= uint32_t(settings.intraRefreshFrames);
			h264.intraRefreshCnt= uint32_t(settings.intraRefreshFrames - 1);
			h264.outputRecoveryPointSEI= 1;
		}

		m_init= {};
		m_init.version= NV_ENC_INITIALIZE_PARAMS_VER;
		m_init.encodeGUID= NV_ENC_CODEC_H264_GUID;
		m_init.presetGUID= NV_ENC_PRESET_P3_GUID;
		m_init.tuningInfo= NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
		m_init.encodeWidth= uint32_t(settings.width);
		m_init.encodeHeight= uint32_t(settings.height);
		m_init.darWidth= uint32_t(settings.width);
		m_init.darHeight= uint32_t(settings.height);
		m_init.maxEncodeWidth= uint32_t(settings.width);
		m_init.maxEncodeHeight= uint32_t(settings.height);
		m_init.frameRateNum= uint32_t(settings.fps);
		m_init.frameRateDen= 1;
		m_init.enablePTD= 1;
		m_init.encodeConfig= &m_config;

		if (!check(m_api.nvEncInitializeEncoder(m_encoder, &m_init), "initializing the encoder", error))
		{
			return false;
		}

#ifndef _WIN32
		// A session on an OpenGL context takes textures only. A frame from
		// memory is loaded into a texture of the encoder's own.
		const bool hasInputBuffer= m_device.gl == nullptr;
#else
		const bool hasInputBuffer= true;
#endif

		if (hasInputBuffer)
		{
			NV_ENC_CREATE_INPUT_BUFFER input= {};
			input.version= NV_ENC_CREATE_INPUT_BUFFER_VER;
			input.width= uint32_t(settings.width);
			input.height= uint32_t(settings.height);
			input.bufferFmt= NV_ENC_BUFFER_FORMAT_NV12;

			if (!check(m_api.nvEncCreateInputBuffer(m_encoder, &input), "creating the input buffer", error))
			{
				return false;
			}

			m_inputBuffer= input.inputBuffer;
		}

		NV_ENC_CREATE_BITSTREAM_BUFFER output= {};
		output.version= NV_ENC_CREATE_BITSTREAM_BUFFER_VER;

		if (!check(m_api.nvEncCreateBitstreamBuffer(m_encoder, &output), "creating the output buffer", error))
		{
			return false;
		}

		m_outputBuffer= output.bitstreamBuffer;
		return true;
	}

	void setBitrate(int kbps) override
	{
		if (m_encoder == nullptr || kbps == m_settings.bitrateKbps)
		{
			return;
		}

		const DeviceScope scope(m_device);

		m_settings.bitrateKbps= kbps;
		applyBitrate(kbps);

		// Changes the rate in place. The rate control keeps its state and no
		// keyframe is sent.
		NV_ENC_RECONFIGURE_PARAMS reconfigure= {};
		reconfigure.version= NV_ENC_RECONFIGURE_PARAMS_VER;
		reconfigure.reInitEncodeParams= m_init;
		reconfigure.reInitEncodeParams.encodeConfig= &m_config;
		reconfigure.resetEncoder= 0;
		reconfigure.forceIDR= 0;

		m_reconfigureFailures+= m_api.nvEncReconfigureEncoder(m_encoder, &reconfigure) == NV_ENC_SUCCESS ? 0 : 1;
	}

	void requestKeyframe() override { m_wantsKeyframe= true; }

	bool encode(const uint8_t* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
				std::string& error) override
	{
		const DeviceScope scope(m_device);

#ifndef _WIN32
		if (m_device.gl != nullptr)
		{
			const int rows= m_settings.height + m_settings.height / 2;

			if (m_ownTexture.name == 0)
			{
				glGenTextures(1, &m_ownTexture.name);
				glBindTexture(GL_TEXTURE_2D, m_ownTexture.name);
				glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, m_settings.width, rows);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
				m_ownTexture.width= m_settings.width;
				m_ownTexture.height= rows;
			}

			glBindTexture(GL_TEXTURE_2D, m_ownTexture.name);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, m_settings.width, rows, GL_RED, GL_UNSIGNED_BYTE, nv12);
			glBindTexture(GL_TEXTURE_2D, 0);
			return encodeTexture(&m_ownTexture, frameIndex, finished, error);
		}
#endif

		NV_ENC_LOCK_INPUT_BUFFER lock= {};
		lock.version= NV_ENC_LOCK_INPUT_BUFFER_VER;
		lock.inputBuffer= m_inputBuffer;

		if (!check(m_api.nvEncLockInputBuffer(m_encoder, &lock), "locking the input buffer", error))
		{
			return false;
		}

		// Luma rows, then the interleaved chroma rows, each at the buffer's pitch.
		auto* destination= static_cast<uint8_t*>(lock.bufferDataPtr);
		const int rows= m_settings.height + m_settings.height / 2;

		for (int row= 0; row < rows; row++)
		{
			std::memcpy(destination + size_t(row) * lock.pitch, nv12 + size_t(row) * m_settings.width,
						size_t(m_settings.width));
		}

		m_api.nvEncUnlockInputBuffer(m_encoder, m_inputBuffer);

		return encodeInput(m_inputBuffer, NV_ENC_BUFFER_FORMAT_NV12, lock.pitch, frameIndex, finished, error);
	}

	bool takesTextures() const override { return m_takesTextures; }

#ifdef _WIN32
	bool encodeTexture(ID3D11Texture2D* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
					   std::string& error) override
	{
		if (!m_takesTextures || nv12 == nullptr)
		{
			error= "the encoder was not opened for textures";
			return false;
		}

		// A texture is made known to the encoder once, and again when it is another.
		if (nv12 != m_registeredTexture)
		{
			unregisterTexture();

			NV_ENC_REGISTER_RESOURCE registration= {};
			registration.version= NV_ENC_REGISTER_RESOURCE_VER;
			registration.resourceType= NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
			registration.resourceToRegister= nv12;
			registration.width= uint32_t(m_settings.width);
			registration.height= uint32_t(m_settings.height);
			registration.bufferFormat= NV_ENC_BUFFER_FORMAT_NV12;
			registration.bufferUsage= NV_ENC_INPUT_IMAGE;

			if (!check(m_api.nvEncRegisterResource(m_encoder, &registration), "registering the frame's texture", error))
			{
				return false;
			}

			m_registeredTexture= nv12;
			m_registeredResource= registration.registeredResource;
		}

		NV_ENC_MAP_INPUT_RESOURCE map= {};
		map.version= NV_ENC_MAP_INPUT_RESOURCE_VER;
		map.registeredResource= m_registeredResource;

		if (!check(m_api.nvEncMapInputResource(m_encoder, &map), "mapping the frame's texture", error))
		{
			return false;
		}

		const bool isEncoded= encodeInput(map.mappedResource, map.mappedBufferFmt, 0, frameIndex, finished, error);

		m_api.nvEncUnmapInputResource(m_encoder, map.mappedResource);
		return isEncoded;
	}
#else
	// The texture is of one channel and holds the picture as NV12 lies in
	// memory: the chroma rows under the luma rows.
	bool encodeTexture(mikantap::GpuTexture* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
					   std::string& error) override
	{
		if (!m_takesTextures || nv12 == nullptr || nv12->name == 0)
		{
			error= "the encoder was not opened for textures";
			return false;
		}

		const DeviceScope scope(m_device);

		// A texture is made known to the encoder once, and again when it is another.
		if (nv12->name != m_registeredName)
		{
			unregisterTexture();

			NV_ENC_INPUT_RESOURCE_OPENGL_TEX texture= {};
			texture.texture= nv12->name;
			texture.target= GL_TEXTURE_2D;

			NV_ENC_REGISTER_RESOURCE registration= {};
			registration.version= NV_ENC_REGISTER_RESOURCE_VER;
			registration.resourceType= NV_ENC_INPUT_RESOURCE_TYPE_OPENGL_TEX;
			registration.resourceToRegister= &texture;
			registration.width= uint32_t(m_settings.width);
			registration.height= uint32_t(m_settings.height);
			registration.pitch= uint32_t(m_settings.width);
			registration.bufferFormat= NV_ENC_BUFFER_FORMAT_NV12;
			registration.bufferUsage= NV_ENC_INPUT_IMAGE;

			if (!check(m_api.nvEncRegisterResource(m_encoder, &registration), "registering the frame's texture", error))
			{
				return false;
			}

			m_registeredTexture= nv12;
			m_registeredName= nv12->name;
			m_registeredResource= registration.registeredResource;
		}

		// What was drawn into the texture is on the card before the encoder reads it.
		glFlush();

		NV_ENC_MAP_INPUT_RESOURCE map= {};
		map.version= NV_ENC_MAP_INPUT_RESOURCE_VER;
		map.registeredResource= m_registeredResource;

		if (!check(m_api.nvEncMapInputResource(m_encoder, &map), "mapping the frame's texture", error))
		{
			return false;
		}

		const bool isEncoded= encodeInput(map.mappedResource, map.mappedBufferFmt, uint32_t(m_settings.width),
										  frameIndex, finished, error);

		m_api.nvEncUnmapInputResource(m_encoder, map.mappedResource);
		return isEncoded;
	}
#endif

	std::string describe() const override
	{
		char text[256];
		std::snprintf(text, sizeof(text),
					  "NVIDIA NVENC direct [preset P3, ultra low latency, constant bitrate, rate buffer %s, "
					  "intra refresh %s, %d rate changes refused%s]",
					  m_settings.bufferFrames > 0 ? (std::to_string(m_settings.bufferFrames) + " frames").c_str()
												  : "default",
					  m_settings.intraRefreshFrames > 1
						  ? ("over " + std::to_string(m_settings.intraRefreshFrames) + " frames").c_str()
						  : "off",
					  m_reconfigureFailures, m_takesTextures ? ", frames as textures" : "");
		return text;
	}

private:
	void unregisterTexture()
	{
		if (m_registeredResource != nullptr)
		{
			m_api.nvEncUnregisterResource(m_encoder, m_registeredResource);
			m_registeredResource= nullptr;
			m_registeredTexture= nullptr;
			m_registeredName= 0;
		}
	}

	// Encodes what is in an input the encoder already holds, a buffer of its
	// own or a mapped texture, and appends the finished frame
	bool encodeInput(NV_ENC_INPUT_PTR input, NV_ENC_BUFFER_FORMAT format, uint32_t pitch, uint32_t frameIndex,
					 std::vector<EncodedFrame>& finished, std::string& error)
	{
		NV_ENC_PIC_PARAMS picture= {};
		picture.version= NV_ENC_PIC_PARAMS_VER;
		picture.inputBuffer= input;
		picture.bufferFmt= format;
		picture.inputWidth= uint32_t(m_settings.width);
		picture.inputHeight= uint32_t(m_settings.height);
		picture.inputPitch= pitch;
		picture.outputBitstream= m_outputBuffer;
		picture.pictureStruct= NV_ENC_PIC_STRUCT_FRAME;
		picture.inputTimeStamp= frameIndex;

		if (m_wantsKeyframe)
		{
			picture.encodePicFlags= NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
			m_wantsKeyframe= false;
		}

		if (!check(m_api.nvEncEncodePicture(m_encoder, &picture), "encoding a frame", error))
		{
			return false;
		}

		NV_ENC_LOCK_BITSTREAM bitstream= {};
		bitstream.version= NV_ENC_LOCK_BITSTREAM_VER;
		bitstream.outputBitstream= m_outputBuffer;

		if (!check(m_api.nvEncLockBitstream(m_encoder, &bitstream), "reading the encoded frame", error))
		{
			return false;
		}

		EncodedFrame frame;
		const auto* bytes= static_cast<const uint8_t*>(bitstream.bitstreamBufferPtr);
		frame.data.assign(bytes, bytes + bitstream.bitstreamSizeInBytes);
		frame.frameIndex= uint32_t(bitstream.outputTimeStamp);
		frame.isKeyframe= bitstream.pictureType == NV_ENC_PIC_TYPE_IDR;

		m_api.nvEncUnlockBitstream(m_encoder, m_outputBuffer);

		finished.push_back(std::move(frame));
		return true;
	}

#ifdef _WIN32
	// The encoder runs on the NVIDIA card, so the device has to be made there.
	bool createDevice(std::string& error)
	{
		ComPtr<IDXGIFactory1> factory;

		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		{
			error= "could not list graphics adapters";
			return false;
		}

		for (UINT index= 0;; index++)
		{
			ComPtr<IDXGIAdapter1> adapter;

			if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND)
			{
				break;
			}

			DXGI_ADAPTER_DESC1 description= {};
			adapter->GetDesc1(&description);

			if (description.VendorId != k_nvidiaVendorId)
			{
				continue;
			}

			if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
											D3D11_SDK_VERSION, &m_device, nullptr, nullptr)))
			{
				return true;
			}
		}

		error= "no NVIDIA graphics adapter";
		return false;
	}
#endif

	void applyBitrate(int kbps)
	{
		const uint32_t bitsPerSecond= uint32_t(kbps) * 1000;
		m_config.rcParams.averageBitRate= bitsPerSecond;
		m_config.rcParams.maxBitRate= bitsPerSecond;

		if (m_settings.bufferFrames > 0)
		{
			// The rate buffer is in bits here. One frame's worth keeps every
			// frame, keyframes included, close to the same size.
			const uint32_t bufferBits= bitsPerSecond / uint32_t(m_settings.fps) * uint32_t(m_settings.bufferFrames);
			m_config.rcParams.vbvBufferSize= bufferBits;
			m_config.rcParams.vbvInitialDelay= bufferBits;
		}
	}

	bool check(NVENCSTATUS status, const char* what, std::string& error)
	{
		if (status == NV_ENC_SUCCESS)
		{
			return true;
		}

		const char* detail= m_encoder != nullptr ? m_api.nvEncGetLastErrorString(m_encoder) : "";
		error= std::string(what) + " failed (NVENC status " + std::to_string(int(status)) + ") "
			   + (detail != nullptr ? detail : "");
		return false;
	}

	EncoderSettings m_settings;
#ifdef _WIN32
	HMODULE m_library= nullptr;
	ComPtr<ID3D11Device> m_device;
#else
	void* m_library= nullptr;
	LinuxDevice m_device;
	// What a frame from memory is loaded into when the session is on OpenGL
	mikantap::GpuTexture m_ownTexture;
#endif
	NV_ENCODE_API_FUNCTION_LIST m_api= {};
	void* m_encoder= nullptr;
	NV_ENC_INITIALIZE_PARAMS m_init= {};
	NV_ENC_CONFIG m_config= {};
	NV_ENC_INPUT_PTR m_inputBuffer= nullptr;
	NV_ENC_OUTPUT_PTR m_outputBuffer= nullptr;
	// Opened on a device of the caller's, and the texture of its made known
	bool m_takesTextures= false;
	const void* m_registeredTexture= nullptr;
	uint32_t m_registeredName= 0;
	NV_ENC_REGISTERED_PTR m_registeredResource= nullptr;
	bool m_wantsKeyframe= false;
	int m_reconfigureFailures= 0;
};
} // namespace

std::unique_ptr<VideoEncoder> createNvencEncoder(std::string& error)
{
	(void)error;
	return std::make_unique<NvencEncoder>();
}

#else

std::unique_ptr<VideoEncoder> createNvencEncoder(std::string& error)
{
	error= "this build has no NVENC support: deps/nvenc/nvEncodeAPI.h was not present";
	return nullptr;
}

#endif
