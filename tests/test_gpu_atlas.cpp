#include "Check.h"
#include "GpuAtlas.h"

#ifdef _WIN32
#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>
#elif defined(__APPLE__)
#import <Metal/Metal.h>
#else
#include "GlCommon.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// The atlas the graphics card builds, held against the one Atlas.cpp builds
// from the same pictures.

using namespace mikantap;

namespace
{
// A depth past which a pixel holds no surface, and the depths the frames use
constexpr float k_emptyDepth= 0.99995f;
constexpr float k_roomDepth= 0.62f;

struct Frame
{
	int width= 0;
	int height= 0;
	std::vector<uint8_t> color;
	int depthWidth= 0;
	int depthHeight= 0;
	std::vector<uint8_t> depth;
	int shadowWidth= 0;
	int shadowHeight= 0;
	std::vector<uint8_t> shadow;

	ClientPictureView view() const
	{
		ClientPictureView picture;

		picture.color= RgbaPictureView{color.data(), width, height, width * 4};

		if (!depth.empty())
		{
			picture.depth= RgbaPictureView{depth.data(), depthWidth, depthHeight, depthWidth * 4};
		}

		if (!shadow.empty())
		{
			picture.shadow= RgbaPictureView{shadow.data(), shadowWidth, shadowHeight, shadowWidth * 4};
		}

		return picture;
	}
};

// Whether the frame draws at this point, given as shares of its size: a disc,
// which stands for a character
bool isDrawnAt(float u, float v)
{
	const float dx= (u - 0.45f) * 1.6f;
	const float dy= v - 0.5f;

	return dx * dx + dy * dy < 0.09f;
}

// Colors that change from pixel to pixel, a disc of alpha, a depth that slopes
// across the disc, a nearer surface the client drew no color on beside it, an
// empty far edge, and a shadow that changes across and down.
Frame makeFrame(int width, int height, int depthWidth, int depthHeight, int shadowWidth, int shadowHeight)
{
	Frame frame;

	frame.width= width;
	frame.height= height;
	frame.color.resize(size_t(width) * size_t(height) * 4);

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			uint8_t* pixel= frame.color.data() + (size_t(y) * width + size_t(x)) * 4;
			const float u= (float(x) + 0.5f) / float(width);
			const float v= (float(y) + 0.5f) / float(height);

			pixel[0]= uint8_t((x * 7 + y * 3) & 0xFF);
			pixel[1]= uint8_t((x * 2 + y * 11 + 40) & 0xFF);
			pixel[2]= uint8_t((x * 13 + y * 5 + 90) & 0xFF);
			pixel[3]= isDrawnAt(u, v) ? uint8_t(128 + ((x + y) & 0x7F)) : uint8_t(0);
		}
	}

	frame.depthWidth= depthWidth;
	frame.depthHeight= depthHeight;
	frame.depth.resize(size_t(depthWidth) * size_t(depthHeight) * 4);

	for (int y= 0; y < depthHeight; y++)
	{
		for (int x= 0; x < depthWidth; x++)
		{
			const float u= (float(x) + 0.5f) / float(depthWidth);
			const float v= (float(y) + 0.5f) / float(depthHeight);
			float value= k_roomDepth + 0.1f * v;

			if (u > 0.92f)
			{
				value= k_emptyDepth;
			}
			else if (isDrawnAt(u, v))
			{
				value= 0.21f + 0.3f * u + 0.07f * v;
			}
			else if (u > 0.7f && u < 0.8f)
			{
				// A holdout: nearer than the room, with no color drawn on it
				value= 0.33f;
			}

			packClientDepth(value, frame.depth.data() + (size_t(y) * depthWidth + size_t(x)) * 4);
		}
	}

	frame.shadowWidth= shadowWidth;
	frame.shadowHeight= shadowHeight;
	frame.shadow.resize(size_t(shadowWidth) * size_t(shadowHeight) * 4);

	for (int y= 0; y < shadowHeight; y++)
	{
		for (int x= 0; x < shadowWidth; x++)
		{
			uint8_t* pixel= frame.shadow.data() + (size_t(y) * shadowWidth + size_t(x)) * 4;

			pixel[0]= uint8_t((x * 3 + y * 5) & 0xFF);
			pixel[1]= 10;
			pixel[2]= 20;
			pixel[3]= 255;
		}
	}

	return frame;
}

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
using TestTexture= ComPtr<ID3D11Texture2D>;
using TextureFormat= DXGI_FORMAT;
constexpr TextureFormat k_rgbaFormat= DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr TextureFormat k_bgraFormat= DXGI_FORMAT_B8G8R8A8_UNORM;

// Everything the tests need of Direct3D
struct Gpu
{
	std::unique_ptr<GpuContext> context;
	std::unique_ptr<GpuAtlas> atlas;

	TestTexture makeTexture(const std::vector<uint8_t>& rgba, int width, int height, DXGI_FORMAT format,
							UINT bindFlags= D3D11_BIND_SHADER_RESOURCE) const
	{
		D3D11_TEXTURE2D_DESC description= {};
		description.Width= UINT(width);
		description.Height= UINT(height);
		description.MipLevels= 1;
		description.ArraySize= 1;
		description.Format= format;
		description.SampleDesc.Count= 1;
		description.Usage= D3D11_USAGE_DEFAULT;
		description.BindFlags= bindFlags;

		std::vector<uint8_t> bytes= rgba;

		// A BGRA texture holds the same picture with red and blue changed over.
		if (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
		{
			for (size_t at= 0; at + 3 < bytes.size(); at+= 4)
			{
				std::swap(bytes[at], bytes[at + 2]);
			}
		}

		D3D11_SUBRESOURCE_DATA data= {};
		data.pSysMem= bytes.data();
		data.SysMemPitch= UINT(width) * 4;

		ComPtr<ID3D11Texture2D> texture;

		CHECK(SUCCEEDED(context->getDevice()->CreateTexture2D(&description, &data, &texture)));
		return texture;
	}

	// Renders an atlas into two plain textures and reads it back as NV12 bytes.
	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size,
				std::vector<uint8_t>& outNv12) const
	{
		ID3D11Device* device= context->getDevice();
		ComPtr<ID3D11Texture2D> planes[2];
		ComPtr<ID3D11RenderTargetView> targets[2];

		for (int plane= 0; plane < 2; plane++)
		{
			D3D11_TEXTURE2D_DESC description= {};
			description.Width= UINT(plane == 0 ? size.atlasWidth : size.atlasWidth / 2);
			description.Height= UINT(plane == 0 ? size.atlasHeight : size.atlasHeight / 2);
			description.MipLevels= 1;
			description.ArraySize= 1;
			description.Format= plane == 0 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;
			description.SampleDesc.Count= 1;
			description.Usage= D3D11_USAGE_DEFAULT;
			description.BindFlags= D3D11_BIND_RENDER_TARGET;

			if (FAILED(device->CreateTexture2D(&description, nullptr, &planes[plane]))
				|| FAILED(device->CreateRenderTargetView(planes[plane].Get(), nullptr, &targets[plane])))
			{
				return false;
			}
		}

		std::string error;

		if (!atlas->render(layout, sources, size, targets[0].Get(), targets[1].Get(), error))
		{
			std::printf("render: %s\n", error.c_str());
			return false;
		}

		const size_t lumaBytes= size_t(size.atlasWidth) * size_t(size.atlasHeight);

		outNv12.assign(lumaBytes + lumaBytes / 2, 0);

		for (int plane= 0; plane < 2; plane++)
		{
			D3D11_TEXTURE2D_DESC description= {};

			planes[plane]->GetDesc(&description);
			description.Usage= D3D11_USAGE_STAGING;
			description.BindFlags= 0;
			description.CPUAccessFlags= D3D11_CPU_ACCESS_READ;

			ComPtr<ID3D11Texture2D> staging;
			D3D11_MAPPED_SUBRESOURCE mapped= {};

			if (FAILED(device->CreateTexture2D(&description, nullptr, &staging)))
			{
				return false;
			}

			context->getContext()->CopyResource(staging.Get(), planes[plane].Get());

			if (FAILED(context->getContext()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
			{
				return false;
			}

			// A chroma row is as many bytes as a luma row: half the samples, two bytes each.
			uint8_t* destination= outNv12.data() + (plane == 0 ? 0 : lumaBytes);

			for (UINT row= 0; row < description.Height; row++)
			{
				std::memcpy(destination + size_t(row) * size_t(size.atlasWidth),
							static_cast<const uint8_t*>(mapped.pData) + size_t(row) * mapped.RowPitch,
							size_t(size.atlasWidth));
			}

			context->getContext()->Unmap(staging.Get(), 0);
		}

		return true;
	}
};

#elif defined(__APPLE__)
// A texture of the test's own, which goes with it
class TestTexture
{
public:
	TestTexture(id<MTLTexture> metalTexture, int width, int height)
		: m_metalTexture(metalTexture)
	{
		m_texture.texture= (__bridge void*)m_metalTexture;
		m_texture.width= width;
		m_texture.height= height;
	}

	GpuTexture* Get() const { return const_cast<GpuTexture*>(&m_texture); }

private:
	id<MTLTexture> m_metalTexture= nil;
	GpuTexture m_texture;
};

// The orders a texture's bytes come in. A shader reads either as red, green,
// blue, alpha.
enum TextureFormat
{
	k_rgbaFormat,
	k_bgraFormat,
};

// Everything the tests need of Metal
struct Gpu
{
	std::unique_ptr<GpuContext> context;
	std::unique_ptr<GpuAtlas> atlas;

	TestTexture makeTexture(const std::vector<uint8_t>& rgba, int width, int height, TextureFormat format) const
	{
		id<MTLDevice> device= (__bridge id<MTLDevice>)context->getMetalDevice();
		std::vector<uint8_t> bytes= rgba;

		// A BGRA texture is given the same picture with red and blue changed over.
		if (format == k_bgraFormat)
		{
			for (size_t at= 0; at + 3 < bytes.size(); at+= 4)
			{
				std::swap(bytes[at], bytes[at + 2]);
			}
		}

		MTLTextureDescriptor* description= [MTLTextureDescriptor
			texture2DDescriptorWithPixelFormat:format == k_bgraFormat ? MTLPixelFormatBGRA8Unorm
																	   : MTLPixelFormatRGBA8Unorm
										 width:NSUInteger(width)
										height:NSUInteger(height)
									 mipmapped:NO];

		description.usage= MTLTextureUsageShaderRead;
		description.storageMode= MTLStorageModeShared;

		id<MTLTexture> texture= [device newTextureWithDescriptor:description];

		CHECK(texture != nil);
		[texture replaceRegion:MTLRegionMake2D(0, 0, NSUInteger(width), NSUInteger(height))
				   mipmapLevel:0
					 withBytes:bytes.data()
				   bytesPerRow:NSUInteger(width) * 4];
		return TestTexture(texture, width, height);
	}

	// Renders an atlas into the frame an encoder would take and reads it back
	// as NV12 bytes.
	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size,
				std::vector<uint8_t>& outNv12) const
	{
		std::string error;
		const std::unique_ptr<GpuFrameSurface> surface=
			GpuFrameSurface::create(*context, size.atlasWidth, size.atlasHeight, error);

		if (!surface || !atlas->render(layout, sources, size, surface->getLuma(), surface->getChroma(), error)
			|| !surface->readBack(outNv12, error))
		{
			std::printf("render: %s\n", error.c_str());
			return false;
		}

		return true;
	}
};

#else
// A texture of the test's own, deleted with it
class TestTexture
{
public:
	TestTexture()= default;
	TestTexture(GpuContext* context, const GpuTexture& texture)
		: m_context(context)
		, m_texture(texture)
	{
	}

	TestTexture(TestTexture&& other) noexcept
		: m_context(other.m_context)
		, m_texture(other.m_texture)
	{
		other.m_texture= GpuTexture();
	}

	~TestTexture()
	{
		if (m_texture.name != 0)
		{
			const GpuScope scope(*m_context);

			glDeleteTextures(1, &m_texture.name);
		}
	}

	GpuTexture* Get() const { return const_cast<GpuTexture*>(&m_texture); }

private:
	GpuContext* m_context= nullptr;
	GpuTexture m_texture;
};

// The orders a texture's bytes come in. OpenGL reads either as red, green,
// blue, alpha once the texture is made.
enum TextureFormat
{
	k_rgbaFormat,
	k_bgraFormat,
};

// Everything the tests need of OpenGL
struct Gpu
{
	std::unique_ptr<GpuContext> context;
	std::unique_ptr<GpuAtlas> atlas;

	TestTexture makeTexture(const std::vector<uint8_t>& rgba, int width, int height, TextureFormat format) const
	{
		const GpuScope scope(*context);
		std::vector<uint8_t> bytes= rgba;
		GpuTexture texture;

		// A BGRA texture is given the same picture with red and blue changed over.
		if (format == k_bgraFormat)
		{
			for (size_t at= 0; at + 3 < bytes.size(); at+= 4)
			{
				std::swap(bytes[at], bytes[at + 2]);
			}
		}

		texture.width= width;
		texture.height= height;
		glGenTextures(1, &texture.name);
		glBindTexture(GL_TEXTURE_2D, texture.name);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format == k_bgraFormat ? GL_BGRA : GL_RGBA,
						GL_UNSIGNED_BYTE, bytes.data());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindTexture(GL_TEXTURE_2D, 0);
		CHECK(glGetError() == GL_NO_ERROR);
		return TestTexture(context.get(), texture);
	}

	// Renders an atlas both ways it can be held, as a luma texture and a chroma
	// texture of two channels, and as one texture of a single channel with the
	// chroma rows under the luma rows, and reads each back as NV12 bytes. The
	// two must be the same bytes.
	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size,
				std::vector<uint8_t>& outNv12) const
	{
		const GpuScope scope(*context);
		const size_t lumaBytes= size_t(size.atlasWidth) * size_t(size.atlasHeight);
		GLuint textures[3]= {};
		GLuint framebuffers[3]= {};
		std::vector<uint8_t> whole(lumaBytes + lumaBytes / 2, 0);
		std::string error;
		bool isDrawn= true;

		glGenTextures(3, textures);
		glGenFramebuffers(3, framebuffers);

		for (int index= 0; index < 3; index++)
		{
			const int width= index == 1 ? size.atlasWidth / 2 : size.atlasWidth;
			const int height=
				index == 0 ? size.atlasHeight : (index == 1 ? size.atlasHeight / 2 : size.atlasHeight * 3 / 2);

			glBindTexture(GL_TEXTURE_2D, textures[index]);
			glTexStorage2D(GL_TEXTURE_2D, 1, index == 1 ? GL_RG8 : GL_R8, width, height);
			glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[index]);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[index], 0);
			isDrawn= isDrawn && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		}

		glBindTexture(GL_TEXTURE_2D, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		GpuTarget luma{framebuffers[0], 0, 0, false};
		GpuTarget chroma{framebuffers[1], 0, 0, false};
		GpuTarget wholeLuma{framebuffers[2], 0, 0, false};
		GpuTarget wholeChroma{framebuffers[2], 0, size.atlasHeight, true};

		if (isDrawn
			&& (!atlas->render(layout, sources, size, &luma, &chroma, error)
				|| !atlas->render(layout, sources, size, &wholeLuma, &wholeChroma, error)))
		{
			std::printf("render: %s\n", error.c_str());
			isDrawn= false;
		}

		if (isDrawn)
		{
			outNv12.assign(lumaBytes + lumaBytes / 2, 0);
			glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[0]);
			glReadPixels(0, 0, size.atlasWidth, size.atlasHeight, GL_RED, GL_UNSIGNED_BYTE, outNv12.data());
			// A chroma row is as many bytes as a luma row: half the samples, two bytes each.
			glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[1]);
			glReadPixels(0, 0, size.atlasWidth / 2, size.atlasHeight / 2, GL_RG, GL_UNSIGNED_BYTE,
						 outNv12.data() + lumaBytes);
			glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[2]);
			glReadPixels(0, 0, size.atlasWidth, size.atlasHeight * 3 / 2, GL_RED, GL_UNSIGNED_BYTE, whole.data());
			glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
			CHECK(glGetError() == GL_NO_ERROR);
			CHECK(whole == outNv12);
		}

		glDeleteFramebuffers(3, framebuffers);
		glDeleteTextures(3, textures);
		return isDrawn;
	}
};

#endif

// The largest difference between two atlases over a box of luma, or of chroma
// when the box is given in chroma rows
int largestDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int atlasWidth, size_t planeOffset,
					  int left, int top, int right, int bottom)
{
	int largest= 0;

	for (int y= top; y < bottom; y++)
	{
		for (int x= left; x < right; x++)
		{
			const size_t at= planeOffset + size_t(y) * size_t(atlasWidth) + size_t(x);

			largest= std::max(largest, std::abs(int(a[at]) - int(b[at])));
		}
	}

	return largest;
}

// Holds every part of a client atlas the card built against the processor's.
void compareClientAtlases(const char* name, const std::vector<uint8_t>& gpu, const std::vector<uint8_t>& cpu,
						  const GpuAtlasSize& size)
{
	const int width= size.pictureWidth;
	const int height= size.pictureHeight;
	const int tileWidth= width / 2;
	const size_t lumaBytes= size_t(size.atlasWidth) * size_t(size.atlasHeight);

	CHECK(gpu.size() == cpu.size());

	if (gpu.size() != cpu.size())
	{
		return;
	}

	const int color= largestDifference(gpu, cpu, size.atlasWidth, 0, 0, 0, width, height);
	const int alpha= largestDifference(gpu, cpu, size.atlasWidth, 0, width, 0, width * 2, height);
	const int coarse= largestDifference(gpu, cpu, size.atlasWidth, 0, 0, height, tileWidth, size.atlasHeight);
	const int fine= largestDifference(gpu, cpu, size.atlasWidth, 0, tileWidth, height, tileWidth * 2, size.atlasHeight);
	const int shadow=
		largestDifference(gpu, cpu, size.atlasWidth, 0, tileWidth * 2, height, tileWidth * 3, size.atlasHeight);
	const int unused=
		largestDifference(gpu, cpu, size.atlasWidth, 0, tileWidth * 3, height, tileWidth * 4, size.atlasHeight);
	const int chroma=
		largestDifference(gpu, cpu, size.atlasWidth, lumaBytes, 0, 0, size.atlasWidth, size.atlasHeight / 2);

	std::printf("%s: largest differences: color %d, alpha %d, coarse depth %d, fine depth %d, shadow %d, chroma %d\n",
				name, color, alpha, coarse, fine, shadow, chroma);

	CHECK(color <= 1);
	CHECK(alpha <= 1);
	CHECK(coarse <= 1);
	CHECK(fine <= 1);
	CHECK(shadow <= 1);
	CHECK(unused == 0);
	CHECK(chroma <= 1);
}

bool packOnProcessor(const Frame& frame, std::vector<uint8_t>& nv12, GpuAtlasSize& outSize)
{
	int atlasWidth= 0;
	int atlasHeight= 0;

	if (!packClientAtlas(frame.view(), nv12, atlasWidth, atlasHeight))
	{
		return false;
	}

	return GpuAtlas::getSize(StreamLayout::client, frame.width, frame.height, 0, outSize)
		   && outSize.atlasWidth == atlasWidth && outSize.atlasHeight == atlasHeight;
}

// A client's frame, with depth and shadow of color's size or of another
void testClientAtlas(const Gpu& gpu, const char* name, int width, int height, int depthWidth, int depthHeight,
					 int shadowWidth, int shadowHeight, TextureFormat format)
{
	const Frame frame= makeFrame(width, height, depthWidth, depthHeight, shadowWidth, shadowHeight);
	std::vector<uint8_t> cpu;
	std::vector<uint8_t> card;
	GpuAtlasSize size;

	CHECK(packOnProcessor(frame, cpu, size));

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, format);
	const TestTexture depth= gpu.makeTexture(frame.depth, frame.depthWidth, frame.depthHeight, format);
	const TestTexture shadow= gpu.makeTexture(frame.shadow, frame.shadowWidth, frame.shadowHeight, format);

	CHECK(gpu.render(StreamLayout::client, GpuAtlasSources{color.Get(), depth.Get(), shadow.Get()}, size, card));
	compareClientAtlases(name, card, cpu, size);
}

// A frame of color alone: no surface anywhere and no shadow
void testColorOnly(const Gpu& gpu)
{
	Frame frame= makeFrame(128, 72, 4, 4, 4, 4);
	std::vector<uint8_t> cpu;
	std::vector<uint8_t> card;
	GpuAtlasSize size;

	frame.depth.clear();
	frame.shadow.clear();

	CHECK(packOnProcessor(frame, cpu, size));

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, k_rgbaFormat);

	CHECK(gpu.render(StreamLayout::client, GpuAtlasSources{color.Get(), nullptr, nullptr}, size, card));
	compareClientAtlases("color only", card, cpu, size);
}

#ifdef _WIN32
// A texture of an sRGB format, and one not made to be read by a shader, are
// read as the bytes they hold.
void testUnreadableTextures(const Gpu& gpu)
{
	const Frame frame= makeFrame(128, 72, 128, 72, 128, 72);
	std::vector<uint8_t> cpu;
	std::vector<uint8_t> card;
	GpuAtlasSize size;

	CHECK(packOnProcessor(frame, cpu, size));

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
	const TestTexture depth= gpu.makeTexture(frame.depth, frame.depthWidth, frame.depthHeight,
											 DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
	const TestTexture shadow= gpu.makeTexture(frame.shadow, frame.shadowWidth, frame.shadowHeight,
											  DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_BIND_RENDER_TARGET);

	CHECK(gpu.render(StreamLayout::client, GpuAtlasSources{color.Get(), depth.Get(), shadow.Get()}, size, card));
	compareClientAtlases("sRGB and unread textures", card, cpu, size);
}
#endif

// The picture atlas of Spout mode, with odd sides that lose a column and a row
void testPictureAtlas(const Gpu& gpu)
{
	const Frame frame= makeFrame(251, 141, 4, 4, 4, 4);
	std::vector<uint8_t> cpu;
	std::vector<uint8_t> card;
	GpuAtlasSize size;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packAtlas(frame.view().color, cpu, atlasWidth, atlasHeight));
	CHECK(GpuAtlas::getSize(StreamLayout::picture, frame.width, frame.height, 0, size));
	CHECK(size.atlasWidth == atlasWidth && size.atlasHeight == atlasHeight);
	CHECK(size.pictureWidth == 250 && size.pictureHeight == 140);

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, k_bgraFormat);

	CHECK(gpu.render(StreamLayout::picture, GpuAtlasSources{color.Get(), nullptr, nullptr}, size, card));
	CHECK(card.size() == cpu.size());

	if (card.size() == cpu.size())
	{
		const size_t lumaBytes= size_t(atlasWidth) * size_t(atlasHeight);
		const int luma= largestDifference(card, cpu, atlasWidth, 0, 0, 0, atlasWidth, atlasHeight);
		const int chroma= largestDifference(card, cpu, atlasWidth, lumaBytes, 0, 0, atlasWidth, atlasHeight / 2);

		std::printf("picture: largest differences: luma %d, chroma %d\n", luma, chroma);
		CHECK(luma <= 1);
		CHECK(chroma <= 1);
	}
}

// A color texture wider than the picture is scaled to it. A flat color stays
// that color, and the depth tile is still the texture's own depths.
void testScaled(const Gpu& gpu)
{
	Frame frame= makeFrame(640, 360, 640, 360, 640, 360);
	GpuAtlasSize size;

	for (size_t at= 0; at < frame.color.size(); at+= 4)
	{
		frame.color[at + 0]= 200;
		frame.color[at + 1]= 100;
		frame.color[at + 2]= 50;
	}

	CHECK(GpuAtlas::getSize(StreamLayout::client, frame.width, frame.height, 480, size));
	CHECK(size.pictureWidth == 480 && size.pictureHeight == 268);
	CHECK(size.atlasWidth == 960 && size.atlasHeight == 402);

	// The processor's atlas of a flat picture of the fitted size gives the color's codes.
	Frame flat= makeFrame(480, 268, 4, 4, 4, 4);
	std::vector<uint8_t> cpu;
	std::vector<uint8_t> card;
	GpuAtlasSize flatSize;

	for (size_t at= 0; at < flat.color.size(); at+= 4)
	{
		flat.color[at + 0]= 200;
		flat.color[at + 1]= 100;
		flat.color[at + 2]= 50;
	}

	CHECK(packOnProcessor(flat, cpu, flatSize));

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, k_rgbaFormat);
	const TestTexture depth= gpu.makeTexture(frame.depth, frame.depthWidth, frame.depthHeight, k_rgbaFormat);
	const TestTexture shadow= gpu.makeTexture(frame.shadow, frame.shadowWidth, frame.shadowHeight, k_rgbaFormat);

	CHECK(gpu.render(StreamLayout::client, GpuAtlasSources{color.Get(), depth.Get(), shadow.Get()}, size, card));
	CHECK(card.size() == cpu.size());

	if (card.size() == cpu.size())
	{
		const size_t lumaBytes= size_t(size.atlasWidth) * size_t(size.atlasHeight);

		CHECK(largestDifference(card, cpu, size.atlasWidth, 0, 0, 0, size.pictureWidth, size.pictureHeight) <= 1);
		CHECK(largestDifference(card, cpu, size.atlasWidth, lumaBytes, 0, 0, size.pictureWidth, size.pictureHeight / 2)
			  <= 1);

		// The middle of the disc is drawn, so its coarse depth is the slope's
		// there, and the far edge holds no surface.
		const uint8_t* strip= card.data() + size_t(size.pictureHeight) * size_t(size.atlasWidth);
		const int tileWidth= size.pictureWidth / 2;
		const int tileHeight= size.pictureHeight / 2;
		const float expected= 0.21f + 0.3f * 0.45f + 0.07f * 0.5f;
		const int middle= strip[size_t(tileHeight / 2) * size_t(size.atlasWidth) + size_t(tileWidth * 45 / 100)];
		const int edge= strip[size_t(tileHeight / 2) * size_t(size.atlasWidth) + size_t(tileWidth - 2)];

		CHECK(std::abs(middle - int(16.f + expected * 219.f + 0.5f)) <= 1);
		CHECK(edge == 235);
	}
}

// How long the pass takes for a full size client frame, the read back of its
// atlas included
void measure(const Gpu& gpu)
{
	const Frame frame= makeFrame(2560, 1440, 2560, 1440, 2560, 1440);
	GpuAtlasSize size;
	std::vector<uint8_t> card;

	CHECK(GpuAtlas::getSize(StreamLayout::client, frame.width, frame.height, 1920, size));

	const TestTexture color= gpu.makeTexture(frame.color, frame.width, frame.height, k_bgraFormat);
	const TestTexture depth= gpu.makeTexture(frame.depth, frame.depthWidth, frame.depthHeight, k_bgraFormat);
	const TestTexture shadow= gpu.makeTexture(frame.shadow, frame.shadowWidth, frame.shadowHeight, k_bgraFormat);
	const GpuAtlasSources sources{color.Get(), depth.Get(), shadow.Get()};

	CHECK(gpu.render(StreamLayout::client, sources, size, card));

	const int passes= 20;
	const auto start= std::chrono::steady_clock::now();

	for (int pass= 0; pass < passes; pass++)
	{
		gpu.render(StreamLayout::client, sources, size, card);
	}

	const double ms= std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

	std::printf("a 2560x1440 client frame into a %dx%d atlas, read back: %.2f ms\n", size.atlasWidth, size.atlasHeight,
				ms / passes);
}
} // namespace

// With the argument "software" the pass runs on the software rasterizer
// even where there is a graphics card, which is what a build machine has.
int main(int argumentCount, char** arguments)
{
	Gpu gpu;
	std::string error;
	const bool isSoftwareAsked= argumentCount > 1 && std::string(arguments[1]) == "software";

	if (!isSoftwareAsked)
	{
		gpu.context= GpuContext::create(GpuAdapter::hardware, error);
	}

	if (!gpu.context)
	{
		std::printf("no graphics card in use (%s), trying the software rasterizer\n", error.c_str());
		gpu.context= GpuContext::create(GpuAdapter::software, error);
	}

	if (!gpu.context)
	{
		// A machine with no graphics device at all has nothing to run the pass on.
		std::printf("no graphics device (%s): the atlas pass was not tested\n", error.c_str());
		return 0;
	}

	std::printf("device: %s\n", gpu.context->describe().c_str());

	gpu.atlas= GpuAtlas::create(*gpu.context, error);
	CHECK(gpu.atlas != nullptr);

	if (!gpu.atlas)
	{
		std::printf("FAILED to make the atlas pass: %s\n", error.c_str());
		return 1;
	}

	testClientAtlas(gpu, "client", 256, 144, 256, 144, 256, 144, k_rgbaFormat);
	testClientAtlas(gpu, "client, BGRA", 256, 144, 256, 144, 256, 144, k_bgraFormat);
	testClientAtlas(gpu, "client, trimmed", 258, 147, 258, 147, 258, 147, k_rgbaFormat);
	testClientAtlas(gpu, "client, smaller depth and shadow", 256, 144, 192, 108, 100, 60, k_rgbaFormat);
	testClientAtlas(gpu, "client, larger depth", 256, 144, 512, 288, 256, 144, k_rgbaFormat);
	testColorOnly(gpu);
#ifdef _WIN32
	testUnreadableTextures(gpu);
#endif
	testPictureAtlas(gpu);
	testScaled(gpu);
	measure(gpu);

	if (g_failedChecks == 0)
	{
		std::printf("all GPU atlas checks passed\n");
	}

	return g_failedChecks == 0 ? 0 : 1;
}
