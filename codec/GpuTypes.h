#pragma once

#include <cstdint>

// What a device, a texture and a place to draw are on each platform's graphics
// API, so the code that passes them along reads the same on both.

#ifdef _WIN32

struct ID3D11Device;
struct ID3D11RenderTargetView;
struct ID3D11Texture2D;

namespace mikantap
{
using GpuDevice= ID3D11Device;
using GpuTexture= ID3D11Texture2D;
using GpuTarget= ID3D11RenderTargetView;
} // namespace mikantap

#elif defined(__APPLE__)

namespace mikantap
{
class GpuContext;

// On macOS the device is the GpuContext, which holds the Metal device.
using GpuDevice= GpuContext;

// A Metal texture of 8 bits a channel, as an id<MTLTexture> that this does not
// keep alive. Row 0 is the top of the picture, here and in every texture and
// target of this code. The frame an encoder takes is the one exception to the
// pointer: there it is the CVPixelBufferRef whose two planes were drawn.
struct GpuTexture
{
	void* texture= nullptr;
	int width= 0;
	int height= 0;
};

// A place a pass draws: an id<MTLTexture> of one channel for luma, or of two
// for chroma
struct GpuTarget
{
	void* texture= nullptr;
};
} // namespace mikantap

#else

namespace mikantap
{
class GpuContext;

// On Linux the device is the OpenGL context itself.
using GpuDevice= GpuContext;

// An OpenGL texture of 8 bits a channel that reads as red, green, blue and
// alpha, whatever order its bytes were made in. Row 0 is the top of the
// picture, here and in every texture and target of this code, so nothing is
// ever turned over.
struct GpuTexture
{
	uint32_t name= 0;
	int width= 0;
	int height= 0;
};

// A place a pass draws: a framebuffer, and where in it the pass's first pixel is
struct GpuTarget
{
	uint32_t framebuffer= 0;
	int x= 0;
	int y= 0;
	// For a chroma target: one byte a sample with U and V side by side, as the
	// chroma rows of an NV12 picture held in a texture of one channel, where
	// otherwise a sample is the two bytes of a texture of two
	bool isInterleaved= false;
};
} // namespace mikantap

#endif
