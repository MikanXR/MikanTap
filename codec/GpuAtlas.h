#pragma once

#include "GpuTypes.h"
#include "TapVideo.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11DeviceContext;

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
	// A software rasterizer, for a machine with no graphics card: WARP on
	// Windows, Mesa's llvmpipe on Linux. macOS has none.
	software,
};

// The one graphics device shared by whatever captures the textures, the atlas
// pass and the encoder. On Windows it is a Direct3D 11 device and its context,
// protected for use from more than one thread, since an encoder works on it
// from its own. On Linux it is an OpenGL context on an EGL device with no
// window, which one thread at a time holds through a GpuScope. On macOS it is
// a Metal device and a command queue on it, which any thread may use.
class GpuContext
{
public:
	virtual ~GpuContext()= default;

	// Empty, with the reason, when no such device can be made.
	static std::unique_ptr<GpuContext> create(GpuAdapter adapter, std::string& error);

	virtual std::string describe() const= 0;

#ifdef _WIN32
	virtual ID3D11Device* getDevice() const= 0;
	virtual ID3D11DeviceContext* getContext() const= 0;
#elif defined(__APPLE__)
	GpuDevice* getDevice() { return this; }

	// The id<MTLDevice>, and an id<MTLCommandQueue> on it. Both are the
	// context's own.
	virtual void* getMetalDevice() const= 0;
	virtual void* getMetalQueue() const= 0;
#else
	// The context on the card of this maker, by its PCI vendor id, where
	// create() takes the best there is. For a caller that must be on the card
	// its encoder is on.
	static std::unique_ptr<GpuContext> createOnVendor(uint32_t vendorId, std::string& error);

	GpuDevice* getDevice() { return this; }

	// Makes the context this thread's until leave(), and keeps every other
	// thread out of it. A thread may enter again inside its own enter().
	virtual void enter()= 0;
	virtual void leave()= 0;

	// The EGLDisplay, for making textures of memory shared with other programs
	virtual void* getDisplay() const= 0;
	// The PCI vendor id of the card, 0 for a software rasterizer
	virtual uint32_t getVendorId() const= 0;
	// The card's DRM render node, as /dev/dri/renderD128, empty when it has none
	virtual std::string getRenderNode() const= 0;
#endif
};

#if !defined(_WIN32) && !defined(__APPLE__)
// Holds a GpuContext for this thread for as long as it lives
class GpuScope
{
public:
	explicit GpuScope(GpuContext& context)
		: m_context(context)
	{
		m_context.enter();
	}

	~GpuScope() { m_context.leave(); }

	GpuScope(const GpuScope&)= delete;
	GpuScope& operator=(const GpuScope&)= delete;

private:
	GpuContext& m_context;
};
#endif

// The textures of one frame, on the GpuContext's device. depth and shadow may
// be null, and either may be another size than color. Each is 8 bits a channel
// in RGBA or BGRA order.
struct GpuAtlasSources
{
	GpuTexture* color= nullptr;
	GpuTexture* depth= nullptr;
	GpuTexture* shadow= nullptr;
};

// The size of the picture an atlas carries and of the atlas itself
struct GpuAtlasSize
{
	int pictureWidth= 0;
	int pictureHeight= 0;
	int atlasWidth= 0;
	int atlasHeight= 0;
};

#ifdef __APPLE__
// A frame the atlas pass draws and an encoder takes with no copy: an NV12
// picture in video range whose memory the graphics card and VideoToolbox
// share.
class GpuFrameSurface
{
public:
	virtual ~GpuFrameSurface()= default;

	// Empty, with the reason, when the card cannot draw into such a frame.
	// The sides are even.
	static std::unique_ptr<GpuFrameSurface> create(GpuContext& context, int width, int height,
												   std::string& error);

	// The two planes, for GpuAtlas::render
	virtual GpuTarget* getLuma()= 0;
	virtual GpuTarget* getChroma()= 0;
	// The frame as VideoEncoder::encodeTexture takes it
	virtual GpuTexture* getFrame()= 0;

	// The frame as NV12 bytes, rows packed
	virtual bool readBack(std::vector<uint8_t>& outNv12, std::string& error)= 0;
};
#endif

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
						GpuTarget* lumaTarget, GpuTarget* chromaTarget, std::string& error)= 0;

	// A texture scaled to no wider than maxWidth and read back as RGBA, rows
	// packed, first row at the top: a picture small enough to show a person
	// without the cost of reading the whole of it.
	virtual bool readPreview(GpuTexture* color, int maxWidth, std::vector<uint8_t>& outPixels, int& outWidth,
							 int& outHeight, std::string& error)= 0;
};
} // namespace mikantap
