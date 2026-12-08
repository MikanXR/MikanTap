#pragma once

#include "TapVideo.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11Texture2D;

// The atlas built on the graphics card, from textures, where Atlas.cpp builds it
// on the processor from pixels in memory. The layouts are the same two. What
// comes out is the processor's atlas to within one code value of color and
// alpha and one luma step of the depth tiles: a shader works in floating point
// where Atlas.cpp works in fixed point.

namespace mikantap
{
// Which graphics adapter a GpuContext is made on
enum class GpuAdapter
{
	// The card a hardware encoder would use: NVIDIA's, else AMD's, else Intel's,
	// else whatever hardware there is
	hardware,
	// Windows' software rasterizer, for a machine with no graphics card
	software,
};

// One Direct3D 11 device and its context, shared by whatever captures the
// textures, the atlas pass and the encoder. The device is protected for use
// from more than one thread, since an encoder works on it from its own.
class GpuContext
{
public:
	virtual ~GpuContext()= default;

	// Empty, with the reason, when no such device can be made.
	static std::unique_ptr<GpuContext> create(GpuAdapter adapter, std::string& error);

	virtual ID3D11Device* getDevice() const= 0;
	virtual ID3D11DeviceContext* getContext() const= 0;
	virtual std::string describe() const= 0;
};

// The textures of one frame, on the GpuContext's device. depth and shadow may
// be null, and either may be another size than color. Each is 8 bits a channel
// in RGBA or BGRA order.
struct GpuAtlasSources
{
	ID3D11Texture2D* color= nullptr;
	ID3D11Texture2D* depth= nullptr;
	ID3D11Texture2D* shadow= nullptr;
};

// The size of the picture an atlas carries and of the atlas itself
struct GpuAtlasSize
{
	int pictureWidth= 0;
	int pictureHeight= 0;
	int atlasWidth= 0;
	int atlasHeight= 0;
};

class GpuAtlas
{
public:
	virtual ~GpuAtlas()= default;

	// Compiles the shaders. Empty, with the reason, when that fails.
	static std::unique_ptr<GpuAtlas> create(GpuContext& context, std::string& error);

	// The atlas for a color texture of colorWidth by colorHeight, fitted to
	// maxPictureWidth when it is wider, and trimmed as the layout asks: to even
	// sides for a picture, to multiples of four for a client's frame. False
	// when there is no such atlas.
	static bool getSize(StreamLayout layout, int colorWidth, int colorHeight, int maxPictureWidth,
						GpuAtlasSize& outSize);

	// Draws the atlas into its luma plane and its chroma plane, which are
	// size.atlasWidth by size.atlasHeight of one byte and half that each way of
	// two bytes: the two planes of an NV12 texture, or two textures of those
	// formats. A color texture larger than the picture is scaled to it. False,
	// with the reason, when a texture is of a format the pass cannot read.
	virtual bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size,
						ID3D11RenderTargetView* lumaTarget, ID3D11RenderTargetView* chromaTarget,
						std::string& error)= 0;

	// A texture scaled to no wider than maxWidth and read back as RGBA, rows
	// packed, first row at the top: a picture small enough to show a person
	// without the cost of reading the whole of it.
	virtual bool readPreview(ID3D11Texture2D* color, int maxWidth, std::vector<uint8_t>& outPixels, int& outWidth,
							 int& outHeight, std::string& error)= 0;
};
} // namespace mikantap
