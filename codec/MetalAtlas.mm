#include "GpuAtlas.h"
#include "Profiler.h"
#include "VtCommon.h"

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <array>
#include <cstring>

// The atlas pass in Metal, and the frame it draws for an encoder. macOS.
//
// The shaders are GlAtlas.cpp's, statement for statement, in Metal's shading
// language. Row 0 of every texture is the top of the picture, and a fragment's
// position counts from the top left, so nothing is turned over.

namespace mikantap
{
namespace
{
// How far a tile's fill reaches, which is Atlas.cpp's
constexpr int k_fillReach= 12;

// The numbers here are Atlas.cpp's: BT.709 limited range in 16.16 fixed point,
// 219 / 255 for alpha and shadow, 16 runs of the fine wave, four base 255
// digits of depth, and 0.999 as the depth that holds no surface.
NSString* const k_shaderSource= @R"metal(
#include <metal_stdlib>
using namespace metal;

struct Params
{
	uint pictureWidth;
	uint pictureHeight;
	uint tileWidth;
	uint tileHeight;
	uint colorWidth;
	uint colorHeight;
	uint depthWidth;
	uint depthHeight;
	uint shadowHeight;
	uint shadowStep;
	uint hasStrip;
	uint hasShadow;
	uint isColorExact;
};

struct Corner
{
	float4 position [[position]];
};

vertex Corner cornerVertex(uint vertexId [[vertex_id]])
{
	float2 corner= float2(float((vertexId << 1) & 2), float(vertexId & 2));
	Corner result;

	result.position= float4(corner * 2.0 - 1.0, 0.0, 1.0);
	return result;
}

// The picture's pixel, which is the texture's own when the two are one size
static float4 colorAt(constant Params& params, texture2d<float> colorTexture, sampler colorSampler, uint x, uint y)
{
	if (params.isColorExact != 0u)
	{
		return colorTexture.read(uint2(x, y));
	}

	float2 uv= (float2(float(x), float(y)) + 0.5) / float2(float(params.pictureWidth), float(params.pictureHeight));
	return colorTexture.sample(colorSampler, uv, level(0.0));
}

// A channel's byte. A texture's own pixel gives it exactly, and a scaled one
// gives the nearest.
static int3 bytesOf(float3 color)
{
	return int3(color * 255.0 + 0.5);
}

static int byteOf(float value)
{
	return int(value * 255.0 + 0.5);
}

// A code value as the target stores it. The quarter keeps it clear of the
// point where the card rounds, whichever way the card rounds.
static float storedCode(int code)
{
	return (float(code) + 0.25) / 255.0;
}

// Atlas.cpp's unitToLuma, in the same order of operations
static float lumaOfUnit(float unit)
{
	float scaled= clamp(unit, 0.0, 1.0) * 219.0;
	float code= 16.0 + scaled;
	float rounded= code + 0.5;

	return storedCode(int(rounded));
}

// 16 + value * 219 / 255, in the fixed point Atlas.cpp uses
static float lumaOfByte(int value)
{
	return storedCode((56284 * value + (16 << 16) + (1 << 15)) >> 16);
}

// A packed depth's bytes as one number that orders as the depth does
static uint keyOf(float4 value)
{
	uint4 bytes= uint4(value * 255.0 + 0.5);
	return (bytes.r << 24) | (bytes.g << 16) | (bytes.b << 8) | bytes.a;
}

static float depthOfKey(uint key)
{
	uint digits= (((key >> 24) * 255u + ((key >> 16) & 255u)) * 255u + ((key >> 8) & 255u)) * 255u + (key & 255u);
	return float(digits) * (1.0 / 4228250625.0);
}

fragment float4 lumaFragment(Corner corner [[stage_in]],
							 constant Params& params [[buffer(0)]],
							 texture2d<float> colorTexture [[texture(0)]],
							 texture2d<float> shadowTexture [[texture(2)]],
							 texture2d<float> tileTexture [[texture(3)]],
							 sampler colorSampler [[sampler(0)]])
{
	uint x= uint(corner.position.x);
	uint y= uint(corner.position.y);
	float luma;

	if (y < params.pictureHeight)
	{
		if (x < params.pictureWidth)
		{
			int3 color= bytesOf(colorAt(params, colorTexture, colorSampler, x, y).rgb);
			luma= storedCode((11966 * color.r + 40254 * color.g + 4064 * color.b + (16 << 16) + (1 << 15)) >> 16);
		}
		else
		{
			luma= lumaOfByte(byteOf(colorAt(params, colorTexture, colorSampler, x - params.pictureWidth, y).a));
		}
	}
	else if (params.hasStrip == 0u)
	{
		luma= storedCode(16);
	}
	else
	{
		uint tileY= y - params.pictureHeight;
		uint tile= x / params.tileWidth;
		uint tileX= x - tile * params.tileWidth;

		if (tile < 2u)
		{
			float depth= tileTexture.read(uint2(tileX, tileY)).r;

			if (tile == 1u)
			{
				float phase= depth * 16.0;
				int run= int(phase);
				float along= phase - float(run);

				depth= (run & 1) == 0 ? along : 1.0 - along;
			}

			luma= lumaOfUnit(depth);
		}
		else if (tile == 2u)
		{
			if (params.hasShadow == 0u)
			{
				luma= storedCode(235);
			}
			else
			{
				uint shadowX= (tileX * params.shadowStep) >> 16;
				uint shadowY= tileY * params.shadowHeight / params.tileHeight;

				luma= lumaOfByte(byteOf(shadowTexture.read(uint2(shadowX, shadowY)).r));
			}
		}
		else
		{
			luma= storedCode(16);
		}
	}

	return float4(luma, 0.0, 0.0, 1.0);
}

// A fragment is one chroma sample, of two channels.
fragment float4 chromaFragment(Corner corner [[stage_in]],
							   constant Params& params [[buffer(0)]],
							   texture2d<float> colorTexture [[texture(0)]],
							   sampler colorSampler [[sampler(0)]])
{
	uint x= uint(corner.position.x);
	uint y= uint(corner.position.y);
	float2 chroma= float2(storedCode(128), storedCode(128));

	if (y < params.pictureHeight / 2u && x < params.pictureWidth / 2u)
	{
		// The sums of a 2 by 2 block carry two more bits than one pixel does.
		int3 sum= bytesOf(colorAt(params, colorTexture, colorSampler, x * 2u, y * 2u).rgb)
				  + bytesOf(colorAt(params, colorTexture, colorSampler, x * 2u + 1u, y * 2u).rgb)
				  + bytesOf(colorAt(params, colorTexture, colorSampler, x * 2u, y * 2u + 1u).rgb)
				  + bytesOf(colorAt(params, colorTexture, colorSampler, x * 2u + 1u, y * 2u + 1u).rgb);
		int cb= (-6596 * sum.r - 22188 * sum.g + 28784 * sum.b + (128 << 18) + (1 << 17)) >> 18;
		int cr= (28784 * sum.r - 26145 * sum.g - 2639 * sum.b + (128 << 18) + (1 << 17)) >> 18;

		chroma= float2(storedCode(cb), storedCode(cr));
	}

	return float4(chroma, 0.0, 1.0);
}

// The picture as it is, for showing to a person
fragment float4 previewFragment(Corner corner [[stage_in]],
								constant Params& params [[buffer(0)]],
								texture2d<float> colorTexture [[texture(0)]],
								sampler colorSampler [[sampler(0)]])
{
	return colorAt(params, colorTexture, colorSampler, uint(corner.position.x), uint(corner.position.y));
}

// A tile sample from its block of the depth texture: the nearest pixel the
// client drew color on and a mark that it is filled, else the block's own
// nearest and no mark.
fragment float4 depthBlockFragment(Corner corner [[stage_in]],
								   constant Params& params [[buffer(0)]],
								   texture2d<float> colorTexture [[texture(0)]],
								   texture2d<float> depthTexture [[texture(1)]])
{
	uint x= uint(corner.position.x);
	uint y= uint(corner.position.y);
	uint firstRow= y * params.depthHeight / params.tileHeight;
	uint endRow= max(firstRow + 1u, (y + 1u) * params.depthHeight / params.tileHeight);
	uint firstColumn= x * params.depthWidth / params.tileWidth;
	uint endColumn= max(firstColumn + 1u, (x + 1u) * params.depthWidth / params.tileWidth);
	uint nearestAny= 0xFFFFFFFFu;
	uint nearestDrawn= 0xFFFFFFFFu;

	for (uint row= firstRow; row < endRow; row++)
	{
		uint colorRow= row * params.colorHeight / params.depthHeight;

		for (uint column= firstColumn; column < endColumn; column++)
		{
			uint key= keyOf(depthTexture.read(uint2(column, row)));
			float alpha= colorTexture.read(uint2(column * params.colorWidth / params.depthWidth, colorRow)).a;

			nearestAny= min(nearestAny, key);

			if (alpha * 255.0 >= 0.5)
			{
				nearestDrawn= min(nearestDrawn, key);
			}
		}
	}

	float drawnDepth= nearestDrawn == 0xFFFFFFFFu ? 1.0 : depthOfKey(nearestDrawn);

	if (drawnDepth < 0.999)
	{
		return float4(drawnDepth, 1.0, 0.0, 1.0);
	}

	return float4(min(1.0, depthOfKey(nearestAny)), 0.0, 0.0, 1.0);
}

// One pass of the fill: a sample not yet filled that touches filled ones takes
// their average, from the state the pass began with.
fragment float4 depthFillFragment(Corner corner [[stage_in]],
								  constant Params& params [[buffer(0)]],
								  texture2d<float> tileTexture [[texture(3)]])
{
	int x= int(corner.position.x);
	int y= int(corner.position.y);
	float2 current= tileTexture.read(uint2(x, y)).rg;

	if (current.g > 0.5)
	{
		return float4(current, 0.0, 1.0);
	}

	float sum= 0.0;
	int count= 0;
	float2 neighbor;

	if (x > 0)
	{
		neighbor= tileTexture.read(uint2(x - 1, y)).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (x + 1 < int(params.tileWidth))
	{
		neighbor= tileTexture.read(uint2(x + 1, y)).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y > 0)
	{
		neighbor= tileTexture.read(uint2(x, y - 1)).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y + 1 < int(params.tileHeight))
	{
		neighbor= tileTexture.read(uint2(x, y + 1)).rg;

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (count > 0)
	{
		float average= sum / float(count);

		return float4(average, 1.0, 0.0, 1.0);
	}

	return float4(current, 0.0, 1.0);
}
)metal";

// What the shaders are told of a frame, laid out as their Params is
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

std::string describeError(const char* what, NSError* error)
{
	std::string text= what;

	if (error != nil && error.localizedDescription != nil)
	{
		text+= ": ";
		text+= error.localizedDescription.UTF8String;
	}

	return text;
}

id<MTLTexture> metalTextureOf(const GpuTexture* texture)
{
	return texture != nullptr ? (__bridge id<MTLTexture>)texture->texture : nil;
}

// Commits what was encoded and waits for the card to finish it, so whoever
// reads a target next reads the whole of it.
bool finish(id<MTLCommandBuffer> commands, std::string& error)
{
	[commands commit];
	[commands waitUntilCompleted];

	if (commands.status != MTLCommandBufferStatusCompleted)
	{
		error= describeError("the graphics card did not finish the pass", commands.error);
		return false;
	}

	return true;
}

// -- GpuContext ----

class GpuContextImpl final : public GpuContext
{
public:
	bool open(GpuAdapter adapter, std::string& error)
	{
		if (adapter == GpuAdapter::software)
		{
			error= "macOS has no software rasterizer";
			return false;
		}

		m_device= MTLCreateSystemDefaultDevice();

		if (m_device == nil)
		{
			error= "this machine has no Metal device";
			return false;
		}

		m_queue= [m_device newCommandQueue];

		if (m_queue == nil)
		{
			error= "the Metal device gave no command queue";
			return false;
		}

		return true;
	}

	std::string describe() const override { return std::string("Metal on ") + m_device.name.UTF8String; }

	void* getMetalDevice() const override { return (__bridge void*)m_device; }
	void* getMetalQueue() const override { return (__bridge void*)m_queue; }

private:
	id<MTLDevice> m_device= nil;
	id<MTLCommandQueue> m_queue= nil;
};

// -- GpuFrameSurface ----

class GpuFrameSurfaceImpl final : public GpuFrameSurface
{
public:
	~GpuFrameSurfaceImpl() override
	{
		// The textures go before the surface they draw into.
		m_lumaTexture= nil;
		m_chromaTexture= nil;

		if (m_buffer != nullptr)
		{
			CVPixelBufferRelease(m_buffer);
		}
	}

	bool open(GpuContext& context, int width, int height, std::string& error)
	{
		id<MTLDevice> device= (__bridge id<MTLDevice>)context.getMetalDevice();
		NSDictionary* attributes= @{
			(__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
			(__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
		};

		if (CVPixelBufferCreate(nullptr, size_t(width), size_t(height), k_vtAtlasPixelFormat,
								(__bridge CFDictionaryRef)attributes, &m_buffer)
			!= kCVReturnSuccess)
		{
			error= "the frame's surface could not be made";
			return false;
		}

		IOSurfaceRef surface= CVPixelBufferGetIOSurface(m_buffer);

		if (surface == nullptr)
		{
			error= "the frame has no surface the graphics card can draw into";
			return false;
		}

		m_lumaTexture= makePlane(device, surface, 0, MTLPixelFormatR8Unorm, width, height);
		m_chromaTexture= makePlane(device, surface, 1, MTLPixelFormatRG8Unorm, width / 2, height / 2);

		if (m_lumaTexture == nil || m_chromaTexture == nil)
		{
			error= "the graphics card cannot draw into an NV12 surface";
			return false;
		}

		m_luma.texture= (__bridge void*)m_lumaTexture;
		m_chroma.texture= (__bridge void*)m_chromaTexture;
		m_frame.texture= m_buffer;
		m_frame.width= width;
		m_frame.height= height;
		return true;
	}

	GpuTarget* getLuma() override { return &m_luma; }
	GpuTarget* getChroma() override { return &m_chroma; }
	GpuTexture* getFrame() override { return &m_frame; }

	bool readBack(std::vector<uint8_t>& outNv12, std::string& error) override
	{
		if (CVPixelBufferLockBaseAddress(m_buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
		{
			error= "the atlas could not be read back";
			return false;
		}

		const size_t width= size_t(m_frame.width);
		const size_t height= size_t(m_frame.height);

		outNv12.resize(width * height * 3 / 2);
		copyPlane(0, outNv12.data(), width, height);
		// A chroma row is as many bytes as a luma row.
		copyPlane(1, outNv12.data() + width * height, width, height / 2);
		CVPixelBufferUnlockBaseAddress(m_buffer, kCVPixelBufferLock_ReadOnly);
		return true;
	}

private:
	static id<MTLTexture> makePlane(id<MTLDevice> device, IOSurfaceRef surface, NSUInteger plane,
									MTLPixelFormat format, int width, int height)
	{
		MTLTextureDescriptor* description= [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
																							  width:NSUInteger(width)
																							 height:NSUInteger(height)
																						  mipmapped:NO];

		description.usage= MTLTextureUsageRenderTarget;
		description.storageMode= MTLStorageModeShared;
		return [device newTextureWithDescriptor:description iosurface:surface plane:plane];
	}

	void copyPlane(size_t plane, uint8_t* out, size_t rowBytes, size_t rows) const
	{
		const auto* source= static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(m_buffer, plane));
		const size_t pitch= CVPixelBufferGetBytesPerRowOfPlane(m_buffer, plane);

		for (size_t row= 0; row < rows; row++)
		{
			std::memcpy(out + row * rowBytes, source + row * pitch, rowBytes);
		}
	}

	CVPixelBufferRef m_buffer= nullptr;
	id<MTLTexture> m_lumaTexture= nil;
	id<MTLTexture> m_chromaTexture= nil;
	GpuTarget m_luma;
	GpuTarget m_chroma;
	GpuTexture m_frame;
};

// -- GpuAtlas ----

class GpuAtlasImpl final : public GpuAtlas
{
public:
	explicit GpuAtlasImpl(GpuContext& context)
		: m_device((__bridge id<MTLDevice>)context.getMetalDevice())
		, m_queue((__bridge id<MTLCommandQueue>)context.getMetalQueue())
	{}

	bool open(std::string& error)
	{
		NSError* failure= nil;
		MTLCompileOptions* options= [[MTLCompileOptions alloc] init];

		// The shaders' arithmetic is done in the order it is written, as
		// Atlas.cpp's is.
		if (@available(macOS 15.0, *))
		{
			options.mathMode= MTLMathModeSafe;
		}
		else
		{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			options.fastMathEnabled= NO;
#pragma clang diagnostic pop
		}

		id<MTLLibrary> library= [m_device newLibraryWithSource:k_shaderSource options:options error:&failure];

		if (library == nil)
		{
			error= describeError("compiling the atlas shaders", failure);
			return false;
		}

		if (!makePipeline(library, @"lumaFragment", MTLPixelFormatR8Unorm, m_luma, error)
			|| !makePipeline(library, @"chromaFragment", MTLPixelFormatRG8Unorm, m_chroma, error)
			|| !makePipeline(library, @"depthBlockFragment", MTLPixelFormatRG32Float, m_depthBlock, error)
			|| !makePipeline(library, @"depthFillFragment", MTLPixelFormatRG32Float, m_depthFill, error)
			|| !makePipeline(library, @"previewFragment", MTLPixelFormatRGBA8Unorm, m_preview, error))
		{
			return false;
		}

		// Only the color is ever read between its pixels.
		MTLSamplerDescriptor* sampler= [[MTLSamplerDescriptor alloc] init];

		sampler.minFilter= MTLSamplerMinMagFilterLinear;
		sampler.magFilter= MTLSamplerMinMagFilterLinear;
		sampler.sAddressMode= MTLSamplerAddressModeClampToEdge;
		sampler.tAddressMode= MTLSamplerAddressModeClampToEdge;
		m_sampler= [m_device newSamplerStateWithDescriptor:sampler];

		// What a pass is given where it has no texture of a kind, since a
		// shader may not be left with none.
		m_blank= makeTarget(MTLPixelFormatRGBA8Unorm, 1, 1);

		if (m_sampler == nil || m_blank == nil)
		{
			error= "the atlas pass's sampler could not be made";
			return false;
		}

		return true;
	}

	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size, GpuTarget* lumaTarget,
				GpuTarget* chromaTarget, std::string& error) override
	{
		const bool isClient= layout == StreamLayout::client;
		id<MTLTexture> colorTexture= metalTextureOf(sources.color);

		if (colorTexture == nil || lumaTarget == nullptr || chromaTarget == nullptr || lumaTarget->texture == nullptr
			|| chromaTarget->texture == nullptr || size.pictureWidth <= 0 || size.pictureHeight <= 0)
		{
			error= "the atlas pass was given no picture";
			return false;
		}

		@autoreleasepool
		{
			const GpuTexture* color= sources.color;
			const GpuTexture* depth=
				isClient && sources.depth != nullptr && sources.depth->texture != nullptr ? sources.depth : nullptr;
			const GpuTexture* shadow=
				isClient && sources.shadow != nullptr && sources.shadow->texture != nullptr ? sources.shadow : nullptr;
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
			params.shadowStep= shadow != nullptr
								   ? uint32_t((uint64_t(shadow->width) << 16) / uint64_t(tileWidth > 0 ? tileWidth : 1))
								   : 0;
			params.hasStrip= isClient ? 1 : 0;
			params.hasShadow= shadow != nullptr ? 1 : 0;
			// A picture trimmed by a few pixels is still the texture's own pixels.
			params.isColorExact= (uint32_t(color->width) & ~3u) == (uint32_t(size.pictureWidth) & ~3u)
										 && (uint32_t(color->height) & ~3u) == (uint32_t(size.pictureHeight) & ~3u)
									 ? 1
									 : 0;

			id<MTLCommandBuffer> commands= [m_queue commandBuffer];
			id<MTLTexture> tileTexture= nil;

			if (isClient)
			{
				if (!makeTiles(tileWidth, tileHeight, error))
				{
					return false;
				}

				if (depth != nullptr)
				{
					// The block pass, then the fill passes from one tile texture
					// to the other and back
					draw(commands, m_depthBlock, m_tiles[0], params, {colorTexture, metalTextureOf(depth), nil, nil});

					for (int pass= 0; pass < k_fillReach; pass++)
					{
						id<MTLTexture> from= m_tiles[size_t(pass % 2)];
						id<MTLTexture> to= m_tiles[size_t((pass + 1) % 2)];

						draw(commands, m_depthFill, to, params, {nil, nil, nil, from});
					}

					tileTexture= m_tiles[size_t(k_fillReach % 2)];
				}
				else
				{
					// No depth is no surface anywhere.
					clear(commands, m_tiles[0]);
					tileTexture= m_tiles[0];
				}
			}

			const std::array<id<MTLTexture>, 4> textures= {colorTexture, nil, metalTextureOf(shadow), tileTexture};

			draw(commands, m_luma, (__bridge id<MTLTexture>)lumaTarget->texture, params, textures);
			draw(commands, m_chroma, (__bridge id<MTLTexture>)chromaTarget->texture, params, textures);
			return finish(commands, error);
		}
	}

	bool readPreview(GpuTexture* texture, int maxWidth, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight,
					 std::string& error) override
	{
		MIKANTAP_ZONE("read preview");

		id<MTLTexture> source= metalTextureOf(texture);

		if (source == nil || maxWidth <= 0 || texture->width <= 0)
		{
			return false;
		}

		const int width= texture->width > maxWidth ? maxWidth : texture->width;
		const int height= int(uint64_t(texture->height) * uint64_t(width) / uint64_t(texture->width));

		if (width <= 0 || height <= 0)
		{
			return false;
		}

		@autoreleasepool
		{
			if (m_previewTexture == nil || m_previewWidth != width || m_previewHeight != height)
			{
				m_previewTexture= makeTarget(MTLPixelFormatRGBA8Unorm, width, height);
				m_previewWidth= width;
				m_previewHeight= height;

				if (m_previewTexture == nil)
				{
					m_previewWidth= 0;
					error= "making the preview's texture failed";
					return false;
				}
			}

			ShaderParams params;

			params.pictureWidth= uint32_t(width);
			params.pictureHeight= uint32_t(height);
			params.isColorExact= width == texture->width ? 1 : 0;

			id<MTLCommandBuffer> commands= [m_queue commandBuffer];

			draw(commands, m_preview, m_previewTexture, params, {source, nil, nil, nil});

			if (!finish(commands, error))
			{
				return false;
			}

			outPixels.resize(size_t(width) * size_t(height) * 4);
			[m_previewTexture getBytes:outPixels.data()
						   bytesPerRow:NSUInteger(width) * 4
							fromRegion:MTLRegionMake2D(0, 0, NSUInteger(width), NSUInteger(height))
						   mipmapLevel:0];
		}

		outWidth= width;
		outHeight= height;
		return true;
	}

private:
	bool makePipeline(id<MTLLibrary> library, NSString* fragmentName, MTLPixelFormat format,
					  id<MTLRenderPipelineState> __strong& outPipeline, std::string& error)
	{
		NSError* failure= nil;
		MTLRenderPipelineDescriptor* description= [[MTLRenderPipelineDescriptor alloc] init];

		description.vertexFunction= [library newFunctionWithName:@"cornerVertex"];
		description.fragmentFunction= [library newFunctionWithName:fragmentName];
		description.colorAttachments[0].pixelFormat= format;
		outPipeline= [m_device newRenderPipelineStateWithDescriptor:description error:&failure];

		if (outPipeline == nil)
		{
			error= describeError((std::string("making the ") + fragmentName.UTF8String + " pass").c_str(), failure);
			return false;
		}

		return true;
	}

	// A texture a pass draws into, which the processor can read
	id<MTLTexture> makeTarget(MTLPixelFormat format, int width, int height)
	{
		MTLTextureDescriptor* description= [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
																							  width:NSUInteger(width)
																							 height:NSUInteger(height)
																						  mipmapped:NO];

		description.usage= MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		description.storageMode= MTLStorageModeShared;
		return [m_device newTextureWithDescriptor:description];
	}

	bool makeTiles(int tileWidth, int tileHeight, std::string& error)
	{
		if (m_tiles[0] != nil && m_tileWidth == tileWidth && m_tileHeight == tileHeight)
		{
			return true;
		}

		for (id<MTLTexture> __strong& tile : m_tiles)
		{
			// Depth and a filled mark
			tile= makeTarget(MTLPixelFormatRG32Float, tileWidth, tileHeight);

			if (tile == nil)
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

	// One pass over the whole of a target. The textures are the color, the
	// depth, the shadow and the tile, each in its own place in every shader.
	void draw(id<MTLCommandBuffer> commands, id<MTLRenderPipelineState> pipeline, id<MTLTexture> target,
			  const ShaderParams& params, const std::array<id<MTLTexture>, 4>& textures)
	{
		MTLRenderPassDescriptor* pass= [MTLRenderPassDescriptor renderPassDescriptor];

		pass.colorAttachments[0].texture= target;
		pass.colorAttachments[0].loadAction= MTLLoadActionDontCare;
		pass.colorAttachments[0].storeAction= MTLStoreActionStore;

		id<MTLRenderCommandEncoder> encoder= [commands renderCommandEncoderWithDescriptor:pass];

		[encoder setRenderPipelineState:pipeline];
		[encoder setFragmentBytes:&params length:sizeof(params) atIndex:0];
		[encoder setFragmentSamplerState:m_sampler atIndex:0];

		for (NSUInteger index= 0; index < textures.size(); index++)
		{
			[encoder setFragmentTexture:textures[index] != nil ? textures[index] : m_blank atIndex:index];
		}

		[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[encoder endEncoding];
	}

	// A tile that says no surface anywhere: the farthest depth and no mark
	void clear(id<MTLCommandBuffer> commands, id<MTLTexture> target)
	{
		MTLRenderPassDescriptor* pass= [MTLRenderPassDescriptor renderPassDescriptor];

		pass.colorAttachments[0].texture= target;
		pass.colorAttachments[0].loadAction= MTLLoadActionClear;
		pass.colorAttachments[0].storeAction= MTLStoreActionStore;
		pass.colorAttachments[0].clearColor= MTLClearColorMake(1.0, 0.0, 0.0, 0.0);
		[[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
	}

	id<MTLDevice> m_device= nil;
	id<MTLCommandQueue> m_queue= nil;

	id<MTLRenderPipelineState> m_luma= nil;
	id<MTLRenderPipelineState> m_chroma= nil;
	id<MTLRenderPipelineState> m_depthBlock= nil;
	id<MTLRenderPipelineState> m_depthFill= nil;
	id<MTLRenderPipelineState> m_preview= nil;
	id<MTLSamplerState> m_sampler= nil;
	id<MTLTexture> m_blank= nil;

	std::array<id<MTLTexture>, 2> m_tiles= {nil, nil};
	int m_tileWidth= 0;
	int m_tileHeight= 0;
	// What a preview is drawn into and read back from
	id<MTLTexture> m_previewTexture= nil;
	int m_previewWidth= 0;
	int m_previewHeight= 0;
};
} // namespace

std::unique_ptr<GpuContext> GpuContext::create(GpuAdapter adapter, std::string& error)
{
	auto context= std::make_unique<GpuContextImpl>();

	if (!context->open(adapter, error))
	{
		return nullptr;
	}

	return context;
}

std::unique_ptr<GpuFrameSurface> GpuFrameSurface::create(GpuContext& context, int width, int height,
														 std::string& error)
{
	auto surface= std::make_unique<GpuFrameSurfaceImpl>();

	if (!surface->open(context, width, height, error))
	{
		return nullptr;
	}

	return surface;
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
