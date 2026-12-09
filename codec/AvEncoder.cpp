#include "AvCommon.h"
#include "CardClock.h"
#include "GlCommon.h"
#include "GpuAtlas.h"
#include "Profiler.h"
#include "VideoCodec.h"

extern "C"
{
#include <libavutil/hwcontext_drm.h>
}

#include <chrono>
#include <cstdio>
#include <cstring>

#include <fstream>
#include <memory>
#include <vector>

// The H.264 encoders libavcodec reaches: x264 on the processor, and the
// graphics card's own through VAAPI, which is how AMD's and Intel's are reached
// on Linux. Linux.
//
// The VAAPI encoder takes its frames from surfaces of the card's. A frame from
// memory is sent up to one. A frame that is a texture on the same card is
// copied into one there: the surface's two planes are made textures of the
// caller's OpenGL context and drawn into. Where the driver will not have its
// surfaces drawn into, the texture is read back and sent up as memory is.

namespace mikantap
{
namespace
{
// A change of bitrate smaller than this share of the rate in use is not worth
// the keyframe it costs an encoder that has to be opened again to follow it
constexpr double k_reopenShare= 0.2;

// The quantizer of the fixed quality mode, about what the bitrates in use here
// come to
constexpr int k_fixedQuality= 26;

constexpr uint32_t k_amdVendorId= 0x1002;
constexpr uint32_t k_intelVendorId= 0x8086;
// A DMA-BUF whose layout its maker did not say
constexpr uint64_t k_noModifier= 0x00FFFFFFFFFFFFFFull;

// Turns the chroma rows of an NV12 picture held in a texture of one channel
// into samples of two: each fragment takes the two bytes side by side.
const char k_chromaVertexSource[]= R"glsl(#version 400 core
void main()
{
	vec2 corner= vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
	gl_Position= vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

const char k_chromaFragmentSource[]= R"glsl(#version 400 core
uniform sampler2D picture;
uniform int lumaRows;
out vec4 target;

void main()
{
	ivec2 at= ivec2(gl_FragCoord.xy);

	target= vec4(texelFetch(picture, ivec2(at.x * 2, lumaRows + at.y), 0).r,
				 texelFetch(picture, ivec2(at.x * 2 + 1, lumaRows + at.y), 0).r, 0.0, 1.0);
}
)glsl";

// The render nodes of the cards VAAPI can encode on, AMD's before Intel's
std::vector<std::string> listVaapiNodes()
{
	std::vector<std::string> amd;
	std::vector<std::string> intel;

	for (int index= 128; index < 136; index++)
	{
		const std::string name= "renderD" + std::to_string(index);
		std::ifstream vendorFile("/sys/class/drm/" + name + "/device/vendor");
		std::string vendor;

		if (!(vendorFile >> vendor))
		{
			continue;
		}

		if (vendor == "0x1002")
		{
			amd.push_back("/dev/dri/" + name);
		}
		else if (vendor == "0x8086")
		{
			intel.push_back("/dev/dri/" + name);
		}
	}

	amd.insert(amd.end(), intel.begin(), intel.end());
	return amd;
}

class AvEncoder final : public VideoEncoder
{
public:
	explicit AvEncoder(bool isVaapi)
		: m_isVaapi(isVaapi)
	{
	}

	~AvEncoder() override
	{
		if (m_gl != nullptr)
		{
			const GpuScope scope(*m_gl);

			releaseSurfaces();
			glDeleteFramebuffers(1, &m_sourceFramebuffer);
			glDeleteVertexArrays(1, &m_vertexArray);

			if (m_chromaProgram != 0)
			{
				glDeleteProgram(m_chromaProgram);
			}
		}
	}

	bool open(const EncoderSettings& settings, std::string& error) override
	{
		quietAvLog();
		m_settings= settings;

		// A device of the caller's is where its textures are. The encoder
		// opens on that card and no other, so a texture need never leave it.
		if (m_isVaapi && settings.device != nullptr && !settings.device->getRenderNode().empty()
			&& (settings.device->getVendorId() == k_amdVendorId || settings.device->getVendorId() == k_intelVendorId))
		{
			m_gl= settings.device;
			m_node= settings.device->getRenderNode();
		}

		m_packet.reset(av_packet_alloc());
		m_frame.reset(av_frame_alloc());

		if (!m_packet || !m_frame)
		{
			error= "out of memory";
			return false;
		}

		return m_isVaapi ? openVaapi(settings.bitrateKbps, error) : openSoftware(error);
	}

	void setBitrate(int kbps) override
	{
		if (kbps <= 0 || !m_context)
		{
			return;
		}

		if (!m_isVaapi)
		{
			// x264 reads these again at the next frame.
			applyRate(*m_context, kbps);
			m_kbps= kbps;
			return;
		}

		// libavcodec gives the VAAPI encoder its rate once, when it is opened.
		// So a change worth following is followed by opening it again at the
		// next frame, which starts with a keyframe.
		m_wantedKbps= kbps;
	}

	void requestKeyframe() override { m_isKeyframeWanted= true; }

	bool encode(const uint8_t* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
				std::string& error) override
	{
		MIKANTAP_ZONE("encode from memory");

		if (!beginFrame(finished, error))
		{
			return false;
		}

		const int width= m_settings.width;
		const int height= m_settings.height;

		if (m_isVaapi)
		{
			// The picture goes up to a surface of the card's.
			AVFrame* memory= m_memoryFrame.get();

			av_frame_unref(memory);
			fillFromNv12(*memory, nv12, width, height);

			int result= av_hwframe_get_buffer(m_context->hw_frames_ctx, m_frame.get(), 0);

			if (result >= 0)
			{
				result= av_hwframe_transfer_data(m_frame.get(), memory, 0);
			}

			if (result < 0)
			{
				error= avErrorText("sending the picture to the graphics card", result);
				return false;
			}
		}
		else
		{
			fillFromNv12(*m_frame, nv12, width, height);
		}

		return sendFrame(frameIndex, finished, error);
	}

	bool takesTextures() const override { return m_gl != nullptr; }

	bool encodeTexture(GpuTexture* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
					   std::string& error) override
	{
		MIKANTAP_ZONE("encode texture");

		if (m_gl == nullptr || nv12 == nullptr || nv12->name == 0)
		{
			error= "the encoder was not opened for textures";
			return false;
		}

		const GpuScope scope(*m_gl);

		if (m_isSurfaceDrawn)
		{
			if (!beginFrame(finished, error))
			{
				return false;
			}

			int result= 0;

			{
				MIKANTAP_ZONE("take a surface");

				result= av_hwframe_get_buffer(m_context->hw_frames_ctx, m_frame.get(), 0);
			}

			if (result < 0)
			{
				error= avErrorText("taking a surface of the graphics card", result);
				return false;
			}

			if (drawIntoSurface(*nv12))
			{
				return sendFrame(frameIndex, finished, error);
			}

			// This driver will not have its surfaces drawn into. Every frame
			// from here is read back.
			av_frame_unref(m_frame.get());
			m_isSurfaceDrawn= false;
		}

		const int rows= m_settings.height + m_settings.height / 2;

		m_readBack.resize(size_t(m_settings.width) * size_t(rows));
		bindSource(*nv12);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glReadPixels(0, 0, m_settings.width, rows, GL_RED, GL_UNSIGNED_BYTE, m_readBack.data());
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		return encode(m_readBack.data(), frameIndex, finished, error);
	}

	std::string describe() const override
	{
		std::string text= m_name;

		if (!m_controls.empty())
		{
			text+= " (" + m_controls + ")";
		}

		if (m_rateReopens > 0)
		{
			text+= ", opened again for a new bitrate " + std::to_string(m_rateReopens) + " times";
		}

		if (m_gl != nullptr)
		{
			text+= m_isSurfaceDrawn ? ", frames as textures" : ", frames as textures read back";
		}

		return text;
	}

	std::string describeRunning() const override { return m_clockNote; }

private:
	// How often the card's clock is read. A read asks the card, which is not
	// free, and the clock does not move often.
	static constexpr std::chrono::seconds k_clockReadInterval{2};

	// A surface of the encoder's as the caller's OpenGL context draws into it:
	// its luma plane and its chroma plane, each a texture behind a framebuffer
	struct Surface
	{
		uintptr_t id= 0;
		EGLImage images[2]= {EGL_NO_IMAGE, EGL_NO_IMAGE};
		GLuint textures[2]= {0, 0};
		GLuint framebuffers[2]= {0, 0};
	};

	// What comes before a frame of either kind: an encoder opened again when
	// the rate asked for is far from the one it has
	bool beginFrame(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MIKANTAP_ZONE("begin frame");

		if (!m_context)
		{
			error= "the encoder is not open";
			return false;
		}

		if (m_isVaapi && m_wantedKbps > 0 && m_settings.rateMode != "cqp"
			&& std::abs(double(m_wantedKbps - m_kbps)) >= double(m_kbps) * k_reopenShare)
		{
			if (!drain(finished, error) || !openVaapi(m_wantedKbps, error))
			{
				return false;
			}

			m_rateReopens++;
		}

		av_frame_unref(m_frame.get());
		return true;
	}

	// Encodes what m_frame holds
	bool sendFrame(uint32_t frameIndex, std::vector<EncodedFrame>& finished, std::string& error)
	{
		m_frame->pts= m_frameIndices.push(frameIndex);
		m_frame->pict_type= m_isKeyframeWanted ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
		m_isKeyframeWanted= false;

		int result= 0;

		{
			MIKANTAP_ZONE("avcodec_send_frame");

			result= avcodec_send_frame(m_context.get(), m_frame.get());
		}

		av_frame_unref(m_frame.get());

		if (result < 0)
		{
			error= avErrorText("encoding", result);
			return false;
		}

		readClock();
		return receive(finished, error);
	}

	// Right after a frame, when the encoder is running and its clock is the one
	// it encodes at
	void readClock()
	{
		if (m_clockPath.empty())
		{
			return;
		}

		const auto now= std::chrono::steady_clock::now();

		if (now < m_nextClockRead)
		{
			return;
		}

		MIKANTAP_ZONE("read the card's clock");

		m_nextClockRead= now + k_clockReadInterval;
		m_clockNote= describeVideoClock(m_clockPath);
	}

	// With the context held. The framebuffer the caller's texture is read through.
	void bindSource(const GpuTexture& nv12)
	{
		if (m_sourceFramebuffer == 0)
		{
			glGenFramebuffers(1, &m_sourceFramebuffer);
		}

		glBindFramebuffer(GL_READ_FRAMEBUFFER, m_sourceFramebuffer);

		if (m_sourceName != nv12.name)
		{
			glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nv12.name, 0);
			m_sourceName= nv12.name;
		}
	}

	// With the context held. Copies the texture into the surface m_frame
	// holds, on the card. False when the surface cannot be drawn into.
	bool drawIntoSurface(const GpuTexture& nv12)
	{
		MIKANTAP_ZONE("copy into the surface");

		const Surface* surface= findSurface();

		if (surface == nullptr || !makeChromaProgram())
		{
			return false;
		}

		const int width= m_settings.width;
		const int height= m_settings.height;

		while (glGetError() != GL_NO_ERROR)
		{
		}

		// The luma rows are a plain copy.
		bindSource(nv12);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, surface->framebuffers[0]);
		glDisable(GL_SCISSOR_TEST);
		glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);

		// The chroma rows go from one byte a sample to two.
		glBindFramebuffer(GL_FRAMEBUFFER, surface->framebuffers[1]);
		glViewport(0, 0, width / 2, height / 2);
		glDisable(GL_BLEND);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_DITHER);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glUseProgram(m_chromaProgram);
		glUniform1i(glGetUniformLocation(m_chromaProgram, "picture"), 0);
		glUniform1i(glGetUniformLocation(m_chromaProgram, "lumaRows"), height);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, nv12.name);
		glBindSampler(0, 0);
		glBindVertexArray(m_vertexArray);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glBindVertexArray(0);
		glBindTexture(GL_TEXTURE_2D, 0);
		glUseProgram(0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		// The encoder reads the surface outside OpenGL, so the drawing has to
		// be done before it is handed over.
		{
			MIKANTAP_ZONE("glFinish");

			glFinish();
		}
		return glGetError() == GL_NO_ERROR;
	}

	bool makeChromaProgram()
	{
		if (m_chromaProgram != 0)
		{
			return true;
		}

		const GLuint vertex= glCreateShader(GL_VERTEX_SHADER);
		const GLuint fragment= glCreateShader(GL_FRAGMENT_SHADER);
		const char* vertexSource= k_chromaVertexSource;
		const char* fragmentSource= k_chromaFragmentSource;
		GLint isLinked= GL_FALSE;

		glShaderSource(vertex, 1, &vertexSource, nullptr);
		glCompileShader(vertex);
		glShaderSource(fragment, 1, &fragmentSource, nullptr);
		glCompileShader(fragment);
		m_chromaProgram= glCreateProgram();
		glAttachShader(m_chromaProgram, vertex);
		glAttachShader(m_chromaProgram, fragment);
		glLinkProgram(m_chromaProgram);
		glGetProgramiv(m_chromaProgram, GL_LINK_STATUS, &isLinked);
		glDeleteShader(vertex);
		glDeleteShader(fragment);

		if (isLinked != GL_TRUE)
		{
			glDeleteProgram(m_chromaProgram);
			m_chromaProgram= 0;
			return false;
		}

		glGenVertexArrays(1, &m_vertexArray);
		return true;
	}

	// With the context held. The surface m_frame holds, made drawable the
	// first time it is met. Null when the driver will not share it so.
	const Surface* findSurface()
	{
		MIKANTAP_ZONE("find surface");

		const auto id= reinterpret_cast<uintptr_t>(m_frame->data[3]);

		for (const Surface& surface : m_surfaces)
		{
			if (surface.id == id)
			{
				return &surface;
			}
		}

		const GlImageTargetTexture imageTargetTexture= getImageTargetTexture();
		std::unique_ptr<AVFrame, AvFrameDeleter> shared(av_frame_alloc());

		if (imageTargetTexture == nullptr || !shared)
		{
			return nullptr;
		}

		shared->format= AV_PIX_FMT_DRM_PRIME;

		if (av_hwframe_map(shared.get(), m_frame.get(), AV_HWFRAME_MAP_WRITE) < 0)
		{
			return nullptr;
		}

		// The surface as DMA-BUFs: its luma plane, then its chroma plane.
		const auto* description= reinterpret_cast<const AVDRMFrameDescriptor*>(shared->data[0]);

		if (description == nullptr || description->nb_layers != 2 || description->layers[0].nb_planes != 1
			|| description->layers[1].nb_planes != 1)
		{
			return nullptr;
		}

		const auto display= static_cast<EGLDisplay>(m_gl->getDisplay());
		Surface surface;
		bool isMade= true;

		surface.id= id;

		for (int plane= 0; plane < 2 && isMade; plane++)
		{
			const AVDRMLayerDescriptor& layer= description->layers[plane];
			const AVDRMObjectDescriptor& object= description->objects[layer.planes[0].object_index];
			std::vector<EGLAttrib> attributes= {EGL_WIDTH,
												EGLAttrib(plane == 0 ? m_settings.width : m_settings.width / 2),
												EGL_HEIGHT,
												EGLAttrib(plane == 0 ? m_settings.height : m_settings.height / 2),
												EGL_LINUX_DRM_FOURCC_EXT,
												EGLAttrib(layer.format),
												EGL_DMA_BUF_PLANE0_FD_EXT,
												EGLAttrib(object.fd),
												EGL_DMA_BUF_PLANE0_OFFSET_EXT,
												EGLAttrib(layer.planes[0].offset),
												EGL_DMA_BUF_PLANE0_PITCH_EXT,
												EGLAttrib(layer.planes[0].pitch)};

			if (object.format_modifier != k_noModifier)
			{
				attributes.push_back(EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT);
				attributes.push_back(EGLAttrib(object.format_modifier & 0xFFFFFFFFu));
				attributes.push_back(EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT);
				attributes.push_back(EGLAttrib(object.format_modifier >> 32));
			}

			attributes.push_back(EGL_NONE);
			surface.images[plane]=
				eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());

			if (surface.images[plane] == EGL_NO_IMAGE)
			{
				eglGetError();
				isMade= false;
				break;
			}

			while (glGetError() != GL_NO_ERROR)
			{
			}

			glGenTextures(1, &surface.textures[plane]);
			glBindTexture(GL_TEXTURE_2D, surface.textures[plane]);
			imageTargetTexture(GL_TEXTURE_2D, surface.images[plane]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glBindTexture(GL_TEXTURE_2D, 0);
			glGenFramebuffers(1, &surface.framebuffers[plane]);
			glBindFramebuffer(GL_FRAMEBUFFER, surface.framebuffers[plane]);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface.textures[plane], 0);
			isMade= glGetError() == GL_NO_ERROR && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}

		if (!isMade)
		{
			releaseSurface(surface);
			return nullptr;
		}

		m_surfaces.push_back(surface);
		return &m_surfaces.back();
	}

	// With the context held
	void releaseSurface(Surface& surface)
	{
		glDeleteFramebuffers(2, surface.framebuffers);
		glDeleteTextures(2, surface.textures);

		for (EGLImage& image : surface.images)
		{
			if (image != EGL_NO_IMAGE)
			{
				eglDestroyImage(static_cast<EGLDisplay>(m_gl->getDisplay()), image);
				image= EGL_NO_IMAGE;
			}
		}
	}

	// With the context held. The surfaces go with the encoder that owned them.
	void releaseSurfaces()
	{
		for (Surface& surface : m_surfaces)
		{
			releaseSurface(surface);
		}

		m_surfaces.clear();
	}

	// Points a frame at an NV12 picture someone else owns
	static void fillFromNv12(AVFrame& frame, const uint8_t* nv12, int width, int height)
	{
		frame.format= AV_PIX_FMT_NV12;
		frame.width= width;
		frame.height= height;
		frame.data[0]= const_cast<uint8_t*>(nv12);
		frame.linesize[0]= width;
		frame.data[1]= const_cast<uint8_t*>(nv12) + size_t(width) * size_t(height);
		frame.linesize[1]= width;
	}

	void applyRate(AVCodecContext& context, int kbps) const
	{
		const int64_t bitsPerSecond= int64_t(kbps) * 1000;

		context.bit_rate= bitsPerSecond;

		if (m_settings.rateMode == "vbr")
		{
			return;
		}

		// A second of buffer where nothing was asked, which is what x264 is
		// usually given for a stream that is watched as it is made
		const int64_t bufferBits= m_settings.bufferFrames > 0
									  ? bitsPerSecond * m_settings.bufferFrames / std::max(m_settings.fps, 1)
									  : bitsPerSecond;

		context.rc_max_rate= bitsPerSecond;
		context.rc_buffer_size= int(std::min<int64_t>(bufferBits, INT32_MAX));
	}

	// What every encoder here is asked for: the picture's size and rate, no
	// frames out of order, and no keyframe after the first unless asked
	std::unique_ptr<AVCodecContext, AvCodecContextDeleter> makeContext(const AVCodec* codec, int kbps) const
	{
		std::unique_ptr<AVCodecContext, AvCodecContextDeleter> context(avcodec_alloc_context3(codec));

		if (!context)
		{
			return context;
		}

		context->width= m_settings.width;
		context->height= m_settings.height;
		context->time_base= AVRational{1, std::max(m_settings.fps, 1)};
		context->framerate= AVRational{std::max(m_settings.fps, 1), 1};
		context->max_b_frames= 0;
		context->gop_size= m_settings.intraRefreshFrames > 1 ? m_settings.intraRefreshFrames : (1 << 30);
		context->profile= FF_PROFILE_H264_HIGH;
		context->color_range= AVCOL_RANGE_MPEG;
		context->colorspace= AVCOL_SPC_BT709;
		context->color_primaries= AVCOL_PRI_BT709;
		context->color_trc= AVCOL_TRC_BT709;
		applyRate(*context, kbps);
		return context;
	}

	bool openSoftware(std::string& error)
	{
		const AVCodec* codec= avcodec_find_encoder_by_name("libx264");

		if (codec == nullptr)
		{
			error= "this libavcodec has no x264 encoder";
			return false;
		}

		auto context= makeContext(codec, m_settings.bitrateKbps);

		if (!context)
		{
			error= "out of memory";
			return false;
		}

		context->pix_fmt= AV_PIX_FMT_NV12;
		av_opt_set(context->priv_data, "preset", "veryfast", 0);
		av_opt_set(context->priv_data, "tune", "zerolatency", 0);
		// A frame marked as a keyframe is one a decoder can start from.
		av_opt_set(context->priv_data, "forced-idr", "1", 0);

		m_controls= m_settings.rateMode == "vbr" ? "average bitrate" : "capped bitrate";

		if (m_settings.intraRefreshFrames > 1)
		{
			av_opt_set(context->priv_data, "intra-refresh", "1", 0);
			m_controls+= ", intra refresh";
		}

		const int result= avcodec_open2(context.get(), codec, nullptr);

		if (result < 0)
		{
			error= avErrorText("opening x264", result);
			return false;
		}

		m_context= std::move(context);
		m_kbps= m_settings.bitrateKbps;
		m_name= "x264 (software)";
		return true;
	}

	// Opens the card's encoder at this rate, on the first card that takes the
	// picture. Called again for a new rate.
	bool openVaapi(int kbps, std::string& error)
	{
		// An encoder opened again has new surfaces.
		if (m_gl != nullptr)
		{
			const GpuScope scope(*m_gl);

			releaseSurfaces();
		}

		const AVCodec* codec= avcodec_find_encoder_by_name("h264_vaapi");

		if (codec == nullptr)
		{
			error= "this libavcodec has no VAAPI encoder";
			return false;
		}

		const std::vector<std::string> nodes= m_node.empty() ? listVaapiNodes() : std::vector<std::string>{m_node};

		if (nodes.empty())
		{
			error= "no AMD or Intel graphics card is on this machine";
			return false;
		}

		std::string failures;

		for (const std::string& node : nodes)
		{
			// Intel's newer cards have only the low power encoder, and others
			// have only the full one.
			for (const bool isLowPower : {false, true})
			{
				std::string nodeError;

				if (openVaapiOn(codec, node, isLowPower, kbps, nodeError))
				{
					m_node= node;
					m_clockPath= getVideoClockPath(node);
					m_kbps= kbps;
					m_wantedKbps= 0;
					m_name= "VAAPI on " + node + (isLowPower ? " (low power)" : "");
					return true;
				}

				failures+= (failures.empty() ? "" : "; ") + node + (isLowPower ? " low power: " : ": ") + nodeError;
			}
		}

		error= failures;
		return false;
	}

	bool openVaapiOn(const AVCodec* codec, const std::string& node, bool isLowPower, int kbps, std::string& error)
	{
		AVBufferRef* deviceRef= nullptr;
		int result= av_hwdevice_ctx_create(&deviceRef, AV_HWDEVICE_TYPE_VAAPI, node.c_str(), nullptr, 0);

		if (result < 0)
		{
			error= avErrorText("opening the card for VAAPI", result);
			return false;
		}

		std::unique_ptr<AVBufferRef, AvBufferDeleter> device(deviceRef);
		std::unique_ptr<AVBufferRef, AvBufferDeleter> frames(av_hwframe_ctx_alloc(device.get()));

		if (!frames)
		{
			error= "out of memory";
			return false;
		}

		auto* framesContext= reinterpret_cast<AVHWFramesContext*>(frames->data);

		framesContext->format= AV_PIX_FMT_VAAPI;
		framesContext->sw_format= AV_PIX_FMT_NV12;
		framesContext->width= m_settings.width;
		framesContext->height= m_settings.height;
		framesContext->initial_pool_size= 0;

		result= av_hwframe_ctx_init(frames.get());

		if (result < 0)
		{
			error= avErrorText("making the card's surfaces", result);
			return false;
		}

		auto context= makeContext(codec, kbps);

		if (!context)
		{
			error= "out of memory";
			return false;
		}

		context->pix_fmt= AV_PIX_FMT_VAAPI;
		context->hw_frames_ctx= av_buffer_ref(frames.get());

		const bool isVariable= m_settings.rateMode == "vbr" || m_settings.rateMode == "pcvbr";
		// A fixed quality, whatever bitrate that comes to. Nothing can be sent
		// over a link this way. It is for measuring a card whose driver holds
		// no bitrate, which is Intel's without its HuC firmware loaded.
		const bool isFixedQuality= m_settings.rateMode == "cqp";

		if (isFixedQuality)
		{
			context->global_quality= k_fixedQuality;
			context->bit_rate= 0;
			context->rc_max_rate= 0;
			context->rc_buffer_size= 0;
		}

		av_opt_set(context->priv_data, "rc_mode", isFixedQuality ? "CQP" : isVariable ? "VBR" : "CBR", 0);
		// One frame in, that frame out
		av_opt_set(context->priv_data, "async_depth", "1", 0);
		av_opt_set(context->priv_data, "low_power", isLowPower ? "1" : "0", 0);
		// No keyframe after the first unless one is asked for
		av_opt_set(context->priv_data, "idr_interval", "0", 0);

		result= avcodec_open2(context.get(), codec, nullptr);

		if (result < 0)
		{
			error= avErrorText("opening the VAAPI encoder", result);
			return false;
		}

		m_memoryFrame.reset(av_frame_alloc());
		m_context= std::move(context);
		m_controls= isFixedQuality ? "fixed quality, no bitrate held"
					: isVariable   ? "variable bitrate"
								   : "constant bitrate";
		// An encoder opened again starts with a keyframe of its own accord.
		return m_memoryFrame != nullptr;
	}

	bool receive(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MIKANTAP_ZONE("receive packets");

		while (true)
		{
			int result= 0;

			{
				MIKANTAP_ZONE("avcodec_receive_packet");

				result= avcodec_receive_packet(m_context.get(), m_packet.get());
			}

			if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
			{
				return true;
			}

			if (result < 0)
			{
				error= avErrorText("encoding", result);
				return false;
			}

			EncodedFrame frame;

			frame.frameIndex= m_frameIndices.take(m_packet->pts);
			frame.isKeyframe= (m_packet->flags & AV_PKT_FLAG_KEY) != 0;
			frame.data.assign(m_packet->data, m_packet->data + m_packet->size);
			finished.push_back(std::move(frame));
			av_packet_unref(m_packet.get());
		}
	}

	// Takes whatever the encoder still holds, before it is closed
	bool drain(std::vector<EncodedFrame>& finished, std::string& error)
	{
		const int result= avcodec_send_frame(m_context.get(), nullptr);

		if (result < 0 && result != AVERROR_EOF)
		{
			error= avErrorText("finishing the stream", result);
			return false;
		}

		return receive(finished, error);
	}

	const bool m_isVaapi;
	EncoderSettings m_settings;
	std::unique_ptr<AVCodecContext, AvCodecContextDeleter> m_context;
	std::unique_ptr<AVPacket, AvPacketDeleter> m_packet;
	std::unique_ptr<AVFrame, AvFrameDeleter> m_frame;
	// The picture in memory on its way to a surface
	std::unique_ptr<AVFrame, AvFrameDeleter> m_memoryFrame;
	FrameIndexQueue m_frameIndices;
	// The card the VAAPI encoder opened on, which a reopen goes back to
	std::string m_node;
	// The file that lists the levels of that card's video clock. Only an AMD
	// card has one.
	std::string m_clockPath;
	std::chrono::steady_clock::time_point m_nextClockRead;
	// What describeRunning says
	std::string m_clockNote;
	int m_kbps= 0;
	// A rate asked for that the open encoder does not have. 0 is none.
	int m_wantedKbps= 0;
	int m_rateReopens= 0;
	bool m_isKeyframeWanted= false;
	std::string m_name;
	std::string m_controls;

	// The caller's OpenGL context, for an encoder that takes textures
	GpuContext* m_gl= nullptr;
	std::vector<Surface> m_surfaces;
	GLuint m_sourceFramebuffer= 0;
	uint32_t m_sourceName= 0;
	GLuint m_chromaProgram= 0;
	GLuint m_vertexArray= 0;
	// False once the driver has refused to have a surface drawn into
	bool m_isSurfaceDrawn= true;
	std::vector<uint8_t> m_readBack;
};
} // namespace
} // namespace mikantap

std::unique_ptr<VideoEncoder> createNvencEncoder(std::string& error);

std::unique_ptr<VideoEncoder> createVideoEncoder(const std::string& name, std::string& error)
{
	if (name == "soft")
	{
		return std::make_unique<mikantap::AvEncoder>(false);
	}

	if (name == "vaapi")
	{
		return std::make_unique<mikantap::AvEncoder>(true);
	}

	if (name == "nvenc")
	{
		return createNvencEncoder(error);
	}

	error= "unknown encoder '" + name + "'";
	return nullptr;
}
