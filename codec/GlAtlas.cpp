#include "GlCommon.h"
#include "GpuAtlas.h"
#include "Profiler.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>

// The graphics device and the atlas pass on Linux: an OpenGL context on an EGL
// device with no window, and GpuAtlas.cpp's passes in GLSL. The arithmetic is
// the same, statement for statement, so the two agree with Atlas.cpp alike.

namespace mikantap
{
namespace
{
constexpr uint32_t k_nvidiaVendorId= 0x10DE;
constexpr uint32_t k_amdVendorId= 0x1002;
constexpr uint32_t k_intelVendorId= 0x8086;

// How many tile samples past the drawn ones take their depth, as in Atlas.cpp
constexpr int k_fillReach= 12;

std::string describeEglError(const char* what)
{
	char text[160];

	std::snprintf(text, sizeof(text), "%s failed (EGL 0x%04X)", what, unsigned(eglGetError()));
	return text;
}

bool hasWord(const char* list, const char* word)
{
	if (list == nullptr)
	{
		return false;
	}

	const size_t length= std::strlen(word);

	for (const char* found= std::strstr(list, word); found != nullptr; found= std::strstr(found + length, word))
	{
		if ((found == list || found[-1] == ' ') && (found[length] == ' ' || found[length] == '\0'))
		{
			return true;
		}
	}

	return false;
}

// The PCI vendor of a DRM device file, as /dev/dri/card1, or 0
uint32_t readVendorOf(const char* deviceFile)
{
	const char* name= deviceFile != nullptr ? std::strrchr(deviceFile, '/') : nullptr;

	if (name == nullptr)
	{
		return 0;
	}

	std::ifstream file(std::string("/sys/class/drm") + name + "/device/vendor");
	uint32_t vendor= 0;

	file >> std::hex >> vendor;
	return file ? vendor : 0;
}

// -- GpuContext ----

class GpuContextImpl final : public GpuContext
{
public:
	~GpuContextImpl() override
	{
		if (m_context != EGL_NO_CONTEXT)
		{
			eglDestroyContext(m_display, m_context);
		}

		// The display is the process's for this device and is left as it is:
		// another context of this process may be on it.
	}

	// wantedVendor 0 takes the best card there is.
	bool open(GpuAdapter adapter, uint32_t wantedVendor, std::string& error)
	{
		const char* clientExtensions= eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);

		if (!hasWord(clientExtensions, "EGL_EXT_device_enumeration")
			&& !hasWord(clientExtensions, "EGL_EXT_device_base"))
		{
			error= "this machine's EGL cannot list its graphics devices";
			return false;
		}

		const auto queryDevices= reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
		const auto queryDeviceString=
			reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
		const auto getPlatformDisplay=
			reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
		EGLDeviceEXT devices[16];
		EGLint deviceCount= 0;

		if (queryDevices == nullptr || queryDeviceString == nullptr || getPlatformDisplay == nullptr
			|| !queryDevices(16, devices, &deviceCount))
		{
			error= describeEglError("listing the graphics devices");
			return false;
		}

		EGLDeviceEXT chosen= EGL_NO_DEVICE_EXT;
		int chosenRank= 0;

		for (EGLint index= 0; index < deviceCount; index++)
		{
			const char* extensions= queryDeviceString(devices[index], EGL_EXTENSIONS);
			const bool isSoftware= hasWord(extensions, "EGL_MESA_device_software");
			const char* deviceFile= hasWord(extensions, "EGL_EXT_device_drm")
										? queryDeviceString(devices[index], EGL_DRM_DEVICE_FILE_EXT)
										: nullptr;
			const char* renderNode= hasWord(extensions, "EGL_EXT_device_drm_render_node")
										? queryDeviceString(devices[index], EGL_DRM_RENDER_NODE_FILE_EXT)
										: nullptr;
			const uint32_t vendor= isSoftware ? 0 : readVendorOf(deviceFile);
			int rank= 0;

			if (adapter == GpuAdapter::software)
			{
				rank= isSoftware ? 1 : 0;
			}
			else if (!isSoftware && vendor != 0 && (wantedVendor == 0 || vendor == wantedVendor))
			{
				rank= vendor == k_nvidiaVendorId ? 4
												 : (vendor == k_amdVendorId ? 3 : (vendor == k_intelVendorId ? 2 : 1));
			}

			if (rank > chosenRank)
			{
				chosen= devices[index];
				chosenRank= rank;
				m_vendorId= vendor;
				m_renderNode= renderNode != nullptr ? renderNode : "";
			}
		}

		if (chosen == EGL_NO_DEVICE_EXT)
		{
			error= adapter == GpuAdapter::software ? "no software rasterizer" : "no graphics adapter";
			return false;
		}

		m_display= getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, chosen, nullptr);

		if (m_display == EGL_NO_DISPLAY || !eglInitialize(m_display, nullptr, nullptr))
		{
			error= describeEglError("opening the graphics device");
			return false;
		}

		const char* extensions= eglQueryString(m_display, EGL_EXTENSIONS);

		if (!hasWord(extensions, "EGL_KHR_surfaceless_context") || !hasWord(extensions, "EGL_KHR_no_config_context"))
		{
			error= "the graphics device cannot draw without a window";
			return false;
		}

		const EGLint attributes[]= {
			EGL_CONTEXT_MAJOR_VERSION,           4,       EGL_CONTEXT_MINOR_VERSION, 0, EGL_CONTEXT_OPENGL_PROFILE_MASK,
			EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};

		if (!eglBindAPI(EGL_OPENGL_API)
			|| (m_context= eglCreateContext(m_display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes))
				   == EGL_NO_CONTEXT)
		{
			error= describeEglError("making the OpenGL context");
			return false;
		}

		enter();

		const char* renderer= reinterpret_cast<const char*>(glGetString(GL_RENDERER));

		m_description= renderer != nullptr ? renderer : "OpenGL";
		// What a pass of this code never wants, set once
		glDisable(GL_DITHER);
		glDisable(GL_BLEND);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_CULL_FACE);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		leave();
		return true;
	}

	std::string describe() const override { return m_description; }

	void enter() override
	{
		{
			MIKANTAP_ZONE("wait for the graphics context");

			m_mutex.lock();
		}

		if (m_depth++ == 0)
		{
			// A thread that draws a window has a context of its own, which it gets
			// back when this one is left
			m_outerDisplay= eglGetCurrentDisplay();
			m_outerContext= eglGetCurrentContext();
			m_outerDraw= eglGetCurrentSurface(EGL_DRAW);
			m_outerRead= eglGetCurrentSurface(EGL_READ);

			eglBindAPI(EGL_OPENGL_API);

			eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
		}
	}

	void leave() override
	{
		if (--m_depth == 0)
		{
			if (m_outerContext != EGL_NO_CONTEXT && m_outerDisplay != EGL_NO_DISPLAY)
			{
				eglMakeCurrent(m_outerDisplay, m_outerDraw, m_outerRead, m_outerContext);
			}
			else
			{
				eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			}

			m_outerContext= EGL_NO_CONTEXT;
		}

		m_mutex.unlock();
	}

	void* getDisplay() const override { return m_display; }
	uint32_t getVendorId() const override { return m_vendorId; }
	std::string getRenderNode() const override { return m_renderNode; }

private:
	EGLDisplay m_display= EGL_NO_DISPLAY;
	EGLContext m_context= EGL_NO_CONTEXT;
	uint32_t m_vendorId= 0;
	std::string m_renderNode;
	std::string m_description;
	std::recursive_mutex m_mutex;
	int m_depth= 0;
	// What the entering thread had current, for leave() to put back
	EGLDisplay m_outerDisplay= EGL_NO_DISPLAY;
	EGLContext m_outerContext= EGL_NO_CONTEXT;
	EGLSurface m_outerDraw= EGL_NO_SURFACE;
	EGLSurface m_outerRead= EGL_NO_SURFACE;
};

// -- The shaders ----

const char k_vertexSource[]= R"glsl(#version 400 core
void main()
{
	vec2 corner= vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
	gl_Position= vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";

// The numbers here are Atlas.cpp's: BT.709 limited range in 16.16 fixed point,
// 219 / 255 for alpha and shadow, 16 runs of the fine wave, four base 255
// digits of depth, and 0.999 as the depth that holds no surface. A fragment's
// row counts from the first row of the target, which is the top of the picture.
const char k_fragmentCommon[]= R"glsl(#version 400 core
uniform uint pictureWidth;
uniform uint pictureHeight;
uniform uint tileWidth;
uniform uint tileHeight;
uniform uint colorWidth;
uniform uint colorHeight;
uniform uint depthWidth;
uniform uint depthHeight;
uniform uint shadowHeight;
uniform uint shadowStep;
uniform uint hasStrip;
uniform uint hasShadow;
uniform uint isColorExact;
uniform uint isInterleaved;
uniform ivec2 targetOrigin;

uniform sampler2D colorTexture;
uniform sampler2D depthTexture;
uniform sampler2D shadowTexture;
uniform sampler2D tileTexture;

out vec4 target;

// The picture's pixel, which is the texture's own when the two are one size
vec4 colorAt(uint x, uint y)
{
	if (isColorExact != 0u)
	{
		return texelFetch(colorTexture, ivec2(x, y), 0);
	}

	vec2 uv= (vec2(float(x), float(y)) + 0.5) / vec2(float(pictureWidth), float(pictureHeight));
	return textureLod(colorTexture, uv, 0.0);
}

// A channel's byte. A texture's own pixel gives it exactly, and a scaled one
// gives the nearest.
ivec3 bytesOf(vec3 color)
{
	return ivec3(color * 255.0 + 0.5);
}

int byteOf(float value)
{
	return int(value * 255.0 + 0.5);
}

// A code value as the target stores it. The quarter keeps it clear of the
// point where the card rounds, whichever way the card rounds.
float storedCode(int code)
{
	return (float(code) + 0.25) / 255.0;
}

// Atlas.cpp's unitToLuma, in the same order of operations
float lumaOfUnit(float unit)
{
	precise float scaled= clamp(unit, 0.0, 1.0) * 219.0;
	precise float code= 16.0 + scaled;
	precise float rounded= code + 0.5;

	return storedCode(int(rounded));
}

// 16 + value * 219 / 255, in the fixed point Atlas.cpp uses
float lumaOfByte(int value)
{
	return storedCode((56284 * value + (16 << 16) + (1 << 15)) >> 16);
}

// A packed depth's bytes as one number that orders as the depth does
uint keyOf(vec4 value)
{
	uvec4 bytes= uvec4(value * 255.0 + 0.5);
	return (bytes.r << 24) | (bytes.g << 16) | (bytes.b << 8) | bytes.a;
}

float depthOfKey(uint key)
{
	uint digits= (((key >> 24) * 255u + ((key >> 16) & 255u)) * 255u + ((key >> 8) & 255u)) * 255u + (key & 255u);
	return float(digits) * (1.0 / 4228250625.0);
}
)glsl";

const char k_lumaSource[]= R"glsl(
void main()
{
	ivec2 position= ivec2(gl_FragCoord.xy) - targetOrigin;
	uint x= uint(position.x);
	uint y= uint(position.y);
	float luma;

	if (y < pictureHeight)
	{
		if (x < pictureWidth)
		{
			ivec3 color= bytesOf(colorAt(x, y).rgb);
			luma= storedCode((11966 * color.r + 40254 * color.g + 4064 * color.b + (16 << 16) + (1 << 15)) >> 16);
		}
		else
		{
			luma= lumaOfByte(byteOf(colorAt(x - pictureWidth, y).a));
		}
	}
	else if (hasStrip == 0u)
	{
		luma= storedCode(16);
	}
	else
	{
		uint tileY= y - pictureHeight;
		uint tile= x / tileWidth;
		uint tileX= x - tile * tileWidth;

		if (tile < 2u)
		{
			precise float depth= texelFetch(tileTexture, ivec2(tileX, tileY), 0).r;

			if (tile == 1u)
			{
				precise float phase= depth * 16.0;
				int run= int(phase);
				precise float along= phase - float(run);

				depth= (run & 1) == 0 ? along : 1.0 - along;
			}

			luma= lumaOfUnit(depth);
		}
		else if (tile == 2u)
		{
			if (hasShadow == 0u)
			{
				luma= storedCode(235);
			}
			else
			{
				uint shadowX= (tileX * shadowStep) >> 16;
				uint shadowY= tileY * shadowHeight / tileHeight;

				luma= lumaOfByte(byteOf(texelFetch(shadowTexture, ivec2(shadowX, shadowY), 0).r));
			}
		}
		else
		{
			luma= storedCode(16);
		}
	}

	target= vec4(luma, 0.0, 0.0, 1.0);
}
)glsl";

// Into a target of two channels a fragment is one chroma sample. Into one of
// a single channel it is half of one: U where its column is even, V where odd.
const char k_chromaSource[]= R"glsl(
void main()
{
	ivec2 position= ivec2(gl_FragCoord.xy) - targetOrigin;
	uint x= isInterleaved != 0u ? uint(position.x) >> 1 : uint(position.x);
	uint y= uint(position.y);
	vec2 chroma= vec2(storedCode(128), storedCode(128));

	if (y < pictureHeight / 2u && x < pictureWidth / 2u)
	{
		// The sums of a 2 by 2 block carry two more bits than one pixel does.
		ivec3 sum= bytesOf(colorAt(x * 2u, y * 2u).rgb) + bytesOf(colorAt(x * 2u + 1u, y * 2u).rgb)
				   + bytesOf(colorAt(x * 2u, y * 2u + 1u).rgb) + bytesOf(colorAt(x * 2u + 1u, y * 2u + 1u).rgb);
		int cb= (-6596 * sum.r - 22188 * sum.g + 28784 * sum.b + (128 << 18) + (1 << 17)) >> 18;
		int cr= (28784 * sum.r - 26145 * sum.g - 2639 * sum.b + (128 << 18) + (1 << 17)) >> 18;

		chroma= vec2(storedCode(cb), storedCode(cr));
	}

	if (isInterleaved != 0u)
	{
		target= vec4((position.x & 1) == 0 ? chroma.x : chroma.y, 0.0, 0.0, 1.0);
	}
	else
	{
		target= vec4(chroma, 0.0, 1.0);
	}
}
)glsl";

// The picture as it is, for showing to a person
const char k_previewSource[]= R"glsl(
void main()
{
	ivec2 position= ivec2(gl_FragCoord.xy) - targetOrigin;

	target= colorAt(uint(position.x), uint(position.y));
}
)glsl";

// A tile sample from its block of the depth texture: the nearest pixel the
// client drew color on and a mark that it is filled, else the block's own
// nearest and no mark.
const char k_depthBlockSource[]= R"glsl(
void main()
{
	ivec2 position= ivec2(gl_FragCoord.xy) - targetOrigin;
	uint x= uint(position.x);
	uint y= uint(position.y);
	uint firstRow= y * depthHeight / tileHeight;
	uint endRow= max(firstRow + 1u, (y + 1u) * depthHeight / tileHeight);
	uint firstColumn= x * depthWidth / tileWidth;
	uint endColumn= max(firstColumn + 1u, (x + 1u) * depthWidth / tileWidth);
	uint nearestAny= 0xFFFFFFFFu;
	uint nearestDrawn= 0xFFFFFFFFu;

	for (uint row= firstRow; row < endRow; row++)
	{
		uint colorRow= row * colorHeight / depthHeight;

		for (uint column= firstColumn; column < endColumn; column++)
		{
			uint key= keyOf(texelFetch(depthTexture, ivec2(column, row), 0));
			float alpha= texelFetch(colorTexture, ivec2(column * colorWidth / depthWidth, colorRow), 0).a;

			nearestAny= min(nearestAny, key);

			if (alpha * 255.0 >= 0.5)
			{
				nearestDrawn= min(nearestDrawn, key);
			}
		}
	}

	precise float drawnDepth= nearestDrawn == 0xFFFFFFFFu ? 1.0 : depthOfKey(nearestDrawn);

	if (drawnDepth < 0.999)
	{
		target= vec4(drawnDepth, 1.0, 0.0, 1.0);
	}
	else
	{
		target= vec4(min(1.0, depthOfKey(nearestAny)), 0.0, 0.0, 1.0);
	}
}
)glsl";

// One pass of the fill: a sample not yet filled that touches filled ones takes
// their average, from the state the pass began with.
const char k_depthFillSource[]= R"glsl(
void main()
{
	ivec2 position= ivec2(gl_FragCoord.xy) - targetOrigin;
	int x= position.x;
	int y= position.y;
	vec2 current= texelFetch(tileTexture, ivec2(x, y), 0).rg;

	if (current.g > 0.5)
	{
		target= vec4(current, 0.0, 1.0);
		return;
	}

	precise float sum= 0.0;
	int count= 0;
	vec2 neighbor;

	if (x > 0)
	{
		neighbor= texelFetch(tileTexture, ivec2(x - 1, y), 0).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (x + 1 < int(tileWidth))
	{
		neighbor= texelFetch(tileTexture, ivec2(x + 1, y), 0).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y > 0)
	{
		neighbor= texelFetch(tileTexture, ivec2(x, y - 1), 0).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y + 1 < int(tileHeight))
	{
		neighbor= texelFetch(tileTexture, ivec2(x, y + 1), 0).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (count > 0)
	{
		precise float average= sum / float(count);

		target= vec4(average, 1.0, 0.0, 1.0);
		return;
	}

	target= vec4(current, 0.0, 1.0);
}
)glsl";

// What the shaders are told of a frame, by the names they declare
struct ShaderParams
{
	uint32_t pictureWidth= 0;
	uint32_t pictureHeight= 0;
	uint32_t tileWidth= 0;
	uint32_t tileHeight= 0;
	uint32_t colorWidth= 0;
	uint32_t colorHeight= 0;
	uint32_t depthWidth= 0;
	uint32_t depthHeight= 0;
	uint32_t shadowHeight= 0;
	uint32_t shadowStep= 0;
	uint32_t hasStrip= 0;
	uint32_t hasShadow= 0;
	uint32_t isColorExact= 0;
};

// -- GpuAtlas ----

class GpuAtlasImpl final : public GpuAtlas
{
public:
	explicit GpuAtlasImpl(GpuContext& context)
		: m_context(context)
	{
	}

	~GpuAtlasImpl() override
	{
		const GpuScope scope(m_context);

		for (const GLuint program : {m_luma, m_chroma, m_depthBlock, m_depthFill, m_preview})
		{
			if (program != 0)
			{
				glDeleteProgram(program);
			}
		}

		for (Tile& tile : m_tiles)
		{
			glDeleteFramebuffers(1, &tile.framebuffer);
			glDeleteTextures(1, &tile.texture);
		}

		glDeleteFramebuffers(1, &m_previewFramebuffer);
		glDeleteTextures(1, &m_previewTexture);
		glDeleteSamplers(1, &m_sampler);
		glDeleteVertexArrays(1, &m_vertexArray);
	}

	bool open(std::string& error)
	{
		const GpuScope scope(m_context);

		if (!makeProgram("luma", k_lumaSource, m_luma, error) || !makeProgram("chroma", k_chromaSource, m_chroma, error)
			|| !makeProgram("depth block", k_depthBlockSource, m_depthBlock, error)
			|| !makeProgram("depth fill", k_depthFillSource, m_depthFill, error)
			|| !makeProgram("preview", k_previewSource, m_preview, error))
		{
			return false;
		}

		glGenVertexArrays(1, &m_vertexArray);
		glGenSamplers(1, &m_sampler);
		glSamplerParameteri(m_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glSamplerParameteri(m_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glSamplerParameteri(m_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glSamplerParameteri(m_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		return true;
	}

	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size, GpuTarget* lumaTarget,
				GpuTarget* chromaTarget, std::string& error) override
	{
		const bool isClient= layout == StreamLayout::client;

		if (sources.color == nullptr || sources.color->name == 0 || lumaTarget == nullptr || chromaTarget == nullptr
			|| size.pictureWidth <= 0 || size.pictureHeight <= 0)
		{
			error= "the atlas pass was given no picture";
			return false;
		}

		const GpuScope scope(m_context);
		const GpuTexture* color= sources.color;
		const GpuTexture* depth=
			isClient && sources.depth != nullptr && sources.depth->name != 0 ? sources.depth : nullptr;
		const GpuTexture* shadow=
			isClient && sources.shadow != nullptr && sources.shadow->name != 0 ? sources.shadow : nullptr;
		const int tileWidth= size.pictureWidth / 2;
		const int tileHeight= size.pictureHeight / 2;
		ShaderParams params;

		params.pictureWidth= uint32_t(size.pictureWidth);
		params.pictureHeight= uint32_t(size.pictureHeight);
		params.tileWidth= uint32_t(tileWidth);
		params.tileHeight= uint32_t(tileHeight);
		params.colorWidth= uint32_t(color->width);
		params.colorHeight= uint32_t(color->height);
		params.depthWidth= depth != nullptr ? uint32_t(depth->width) : 1;
		params.depthHeight= depth != nullptr ? uint32_t(depth->height) : 1;
		params.shadowHeight= shadow != nullptr ? uint32_t(shadow->height) : 1;
		params.shadowStep=
			shadow != nullptr ? uint32_t((uint64_t(shadow->width) << 16) / uint64_t(tileWidth > 0 ? tileWidth : 1)) : 0;
		params.hasStrip= isClient ? 1 : 0;
		params.hasShadow= shadow != nullptr ? 1 : 0;
		// A picture trimmed by a few pixels is still the texture's own pixels.
		params.isColorExact= (uint32_t(color->width) & ~3u) == (uint32_t(size.pictureWidth) & ~3u)
									 && (uint32_t(color->height) & ~3u) == (uint32_t(size.pictureHeight) & ~3u)
								 ? 1
								 : 0;

		setState();

		GLuint tileTexture= 0;

		if (isClient)
		{
			if (!makeTiles(tileWidth, tileHeight, error))
			{
				return false;
			}

			if (depth != nullptr)
			{
				// The block pass, then the fill passes from one tile texture to
				// the other and back
				draw(m_depthBlock, params, GpuTarget{m_tiles[0].framebuffer, 0, 0, false}, tileWidth, tileHeight,
					 {color->name, depth->name, 0, 0});

				for (int pass= 0; pass < k_fillReach; pass++)
				{
					const Tile& from= m_tiles[size_t(pass % 2)];
					const Tile& to= m_tiles[size_t((pass + 1) % 2)];

					draw(m_depthFill, params, GpuTarget{to.framebuffer, 0, 0, false}, tileWidth, tileHeight,
						 {0, 0, 0, from.texture});
				}

				tileTexture= m_tiles[size_t(k_fillReach % 2)].texture;
			}
			else
			{
				// No depth is no surface anywhere.
				glBindFramebuffer(GL_FRAMEBUFFER, m_tiles[0].framebuffer);
				glClearColor(1.f, 0.f, 0.f, 0.f);
				glClear(GL_COLOR_BUFFER_BIT);
				tileTexture= m_tiles[0].texture;
			}
		}

		const std::array<GLuint, 4> textures= {color->name, 0, shadow != nullptr ? shadow->name : 0, tileTexture};

		draw(m_luma, params, *lumaTarget, size.atlasWidth, size.atlasHeight, textures);
		// A target of one channel holds a chroma row in as many bytes as a
		// luma row.
		draw(m_chroma, params, *chromaTarget, chromaTarget->isInterleaved ? size.atlasWidth : size.atlasWidth / 2,
			 size.atlasHeight / 2, textures);

		clearBindings();
		return true;
	}

	bool readPreview(GpuTexture* texture, int maxWidth, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight,
					 std::string& error) override
	{
		MIKANTAP_ZONE("read preview");

		if (texture == nullptr || texture->name == 0 || maxWidth <= 0 || texture->width <= 0)
		{
			return false;
		}

		const int width= texture->width > maxWidth ? maxWidth : texture->width;
		const int height= int(uint64_t(texture->height) * uint64_t(width) / uint64_t(texture->width));

		if (width <= 0 || height <= 0)
		{
			return false;
		}

		const GpuScope scope(m_context);

		if (!makePreviewTexture(width, height, error))
		{
			return false;
		}

		ShaderParams params;

		params.pictureWidth= uint32_t(width);
		params.pictureHeight= uint32_t(height);
		params.isColorExact= width == texture->width ? 1 : 0;

		setState();
		draw(m_preview, params, GpuTarget{m_previewFramebuffer, 0, 0, false}, width, height, {texture->name, 0, 0, 0});

		outPixels.resize(size_t(width) * size_t(height) * 4);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, m_previewFramebuffer);
		glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, outPixels.data());
		clearBindings();

		outWidth= width;
		outHeight= height;
		return true;
	}

private:
	// A tile texture of depth and a filled mark, and the framebuffer that draws into it
	struct Tile
	{
		GLuint texture= 0;
		GLuint framebuffer= 0;
	};

	bool makeShader(GLenum kind, const char* name, const char* common, const char* body, GLuint& outShader,
					std::string& error)
	{
		const char* const sources[2]= {common, body};
		GLint isCompiled= GL_FALSE;

		outShader= glCreateShader(kind);
		glShaderSource(outShader, body != nullptr ? 2 : 1, sources, nullptr);
		glCompileShader(outShader);
		glGetShaderiv(outShader, GL_COMPILE_STATUS, &isCompiled);

		if (isCompiled != GL_TRUE)
		{
			char log[1024]= {};

			glGetShaderInfoLog(outShader, sizeof(log) - 1, nullptr, log);
			glDeleteShader(outShader);
			outShader= 0;
			error= std::string("compiling the ") + name + " shader: " + log;
			return false;
		}

		return true;
	}

	bool makeProgram(const char* name, const char* fragmentBody, GLuint& outProgram, std::string& error)
	{
		GLuint vertex= 0;
		GLuint fragment= 0;

		if (!makeShader(GL_VERTEX_SHADER, "vertex", k_vertexSource, nullptr, vertex, error))
		{
			return false;
		}

		if (!makeShader(GL_FRAGMENT_SHADER, name, k_fragmentCommon, fragmentBody, fragment, error))
		{
			glDeleteShader(vertex);
			return false;
		}

		GLint isLinked= GL_FALSE;

		outProgram= glCreateProgram();
		glAttachShader(outProgram, vertex);
		glAttachShader(outProgram, fragment);
		glLinkProgram(outProgram);
		glGetProgramiv(outProgram, GL_LINK_STATUS, &isLinked);
		glDeleteShader(vertex);
		glDeleteShader(fragment);

		if (isLinked != GL_TRUE)
		{
			char log[1024]= {};

			glGetProgramInfoLog(outProgram, sizeof(log) - 1, nullptr, log);
			glDeleteProgram(outProgram);
			outProgram= 0;
			error= std::string("linking the ") + name + " shader: " + log;
			return false;
		}

		// Each kind of texture has its own unit, in every program.
		glUseProgram(outProgram);
		glUniform1i(glGetUniformLocation(outProgram, "colorTexture"), 0);
		glUniform1i(glGetUniformLocation(outProgram, "depthTexture"), 1);
		glUniform1i(glGetUniformLocation(outProgram, "shadowTexture"), 2);
		glUniform1i(glGetUniformLocation(outProgram, "tileTexture"), 3);
		glUseProgram(0);
		return true;
	}

	// Everything a pass needs but its program, its target and its textures
	void setState()
	{
		glDisable(GL_DITHER);
		glDisable(GL_BLEND);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_CULL_FACE);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glBindVertexArray(m_vertexArray);
		// Only the color is ever read between its pixels.
		glBindSampler(0, m_sampler);
	}

	// Nothing of a pass is left bound for whoever uses the context next.
	void clearBindings()
	{
		for (GLenum unit= 0; unit < 4; unit++)
		{
			glActiveTexture(GL_TEXTURE0 + unit);
			glBindTexture(GL_TEXTURE_2D, 0);
		}

		glActiveTexture(GL_TEXTURE0);
		glBindSampler(0, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glBindVertexArray(0);
		glUseProgram(0);
	}

	void setUniform(GLuint program, const char* name, uint32_t value)
	{
		const GLint location= glGetUniformLocation(program, name);

		if (location >= 0)
		{
			glUniform1ui(location, value);
		}
	}

	// One pass over the whole of a target
	void draw(GLuint program, const ShaderParams& params, const GpuTarget& target, int width, int height,
			  const std::array<GLuint, 4>& textures)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
		glViewport(target.x, target.y, width, height);

		for (GLenum unit= 0; unit < 4; unit++)
		{
			glActiveTexture(GL_TEXTURE0 + unit);
			glBindTexture(GL_TEXTURE_2D, textures[unit]);
		}

		glUseProgram(program);
		setUniform(program, "pictureWidth", params.pictureWidth);
		setUniform(program, "pictureHeight", params.pictureHeight);
		setUniform(program, "tileWidth", params.tileWidth);
		setUniform(program, "tileHeight", params.tileHeight);
		setUniform(program, "colorWidth", params.colorWidth);
		setUniform(program, "colorHeight", params.colorHeight);
		setUniform(program, "depthWidth", params.depthWidth);
		setUniform(program, "depthHeight", params.depthHeight);
		setUniform(program, "shadowHeight", params.shadowHeight);
		setUniform(program, "shadowStep", params.shadowStep);
		setUniform(program, "hasStrip", params.hasStrip);
		setUniform(program, "hasShadow", params.hasShadow);
		setUniform(program, "isColorExact", params.isColorExact);
		setUniform(program, "isInterleaved", target.isInterleaved ? 1 : 0);

		const GLint origin= glGetUniformLocation(program, "targetOrigin");

		if (origin >= 0)
		{
			glUniform2i(origin, target.x, target.y);
		}

		glDrawArrays(GL_TRIANGLES, 0, 3);
	}

	// A texture a pass draws into, with the framebuffer that does it
	bool makeTarget(GLenum format, int width, int height, GLuint& outTexture, GLuint& outFramebuffer)
	{
		glDeleteFramebuffers(1, &outFramebuffer);
		glDeleteTextures(1, &outTexture);
		glGenTextures(1, &outTexture);
		glBindTexture(GL_TEXTURE_2D, outTexture);
		glTexStorage2D(GL_TEXTURE_2D, 1, format, width, height);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindTexture(GL_TEXTURE_2D, 0);
		glGenFramebuffers(1, &outFramebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, outFramebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outTexture, 0);

		const bool isComplete= glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		return isComplete;
	}

	bool makePreviewTexture(int width, int height, std::string& error)
	{
		if (m_previewTexture != 0 && m_previewWidth == width && m_previewHeight == height)
		{
			return true;
		}

		if (!makeTarget(GL_RGBA8, width, height, m_previewTexture, m_previewFramebuffer))
		{
			m_previewWidth= 0;
			error= "making the preview's texture failed";
			return false;
		}

		m_previewWidth= width;
		m_previewHeight= height;
		return true;
	}

	bool makeTiles(int tileWidth, int tileHeight, std::string& error)
	{
		if (m_tiles[0].texture != 0 && m_tileWidth == tileWidth && m_tileHeight == tileHeight)
		{
			return true;
		}

		for (Tile& tile : m_tiles)
		{
			if (!makeTarget(GL_RG32F, tileWidth, tileHeight, tile.texture, tile.framebuffer))
			{
				m_tileWidth= 0;
				error= "making the depth tile textures failed";
				return false;
			}
		}

		m_tileWidth= tileWidth;
		m_tileHeight= tileHeight;
		return true;
	}

	GpuContext& m_context;

	GLuint m_luma= 0;
	GLuint m_chroma= 0;
	GLuint m_depthBlock= 0;
	GLuint m_depthFill= 0;
	GLuint m_preview= 0;
	GLuint m_vertexArray= 0;
	GLuint m_sampler= 0;

	std::array<Tile, 2> m_tiles;
	int m_tileWidth= 0;
	int m_tileHeight= 0;
	// What a preview is drawn into and read back from
	GLuint m_previewTexture= 0;
	GLuint m_previewFramebuffer= 0;
	int m_previewWidth= 0;
	int m_previewHeight= 0;
};

std::unique_ptr<GpuContext> openContext(GpuAdapter adapter, uint32_t vendorId, std::string& error)
{
	auto context= std::make_unique<GpuContextImpl>();

	if (!context->open(adapter, vendorId, error))
	{
		return nullptr;
	}

	return context;
}
} // namespace

std::unique_ptr<GpuContext> GpuContext::create(GpuAdapter adapter, std::string& error)
{
	return openContext(adapter, 0, error);
}

std::unique_ptr<GpuContext> GpuContext::createOnVendor(uint32_t vendorId, std::string& error)
{
	return openContext(GpuAdapter::hardware, vendorId, error);
}

std::unique_ptr<GpuAtlas> GpuAtlas::create(GpuContext& context, std::string& error)
{
	auto atlas= std::make_unique<GpuAtlasImpl>(context);

	if (!atlas->open(error))
	{
		return nullptr;
	}

	return atlas;
}
} // namespace mikantap
