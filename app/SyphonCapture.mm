#include "SyphonCapture.h"

#include "GpuAtlas.h"
#include "TapVideo.h"

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <Syphon/SyphonMetalClient.h>
#import <Syphon/SyphonServerDirectory.h>

#include <utility>

namespace mikantap::app
{
namespace
{
// How long the first listing turns the main run loop for the servers' answers
constexpr double k_firstListingSeconds= 0.25;

// A server's frame turned over: a surface's first row is the bottom of the
// picture, and a texture's here is the top.
NSString* const k_turnShaderSource= @R"metal(
#include <metal_stdlib>
using namespace metal;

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

fragment float4 turnFragment(Corner corner [[stage_in]], texture2d<float> frame [[texture(0)]])
{
	return frame.read(uint2(uint(corner.position.x), frame.get_height() - 1u - uint(corner.position.y)));
}
)metal";

std::string textOf(NSString* string) { return string != nil ? std::string(string.UTF8String) : std::string(); }

// A server as a sender is named: "App: Server", or the one of the two it has
std::string describeServer(NSDictionary* server)
{
	const std::string appName= textOf(server[SyphonServerDescriptionAppNameKey]);
	const std::string serverName= textOf(server[SyphonServerDescriptionNameKey]);

	if (appName.empty() || serverName.empty())
	{
		return appName + serverName;
	}

	return appName + ": " + serverName;
}

// The server a sender's name means, nil when none is running. The name in full
// comes first. A server's own name alone is taken when every server that has
// it reads the same in full. A server that was restarted can leave its old one
// listed beside the new for a moment, so of servers that read the same the
// last listed is taken.
NSDictionary* findServer(const std::string& senderName)
{
	NSDictionary* byFullName= nil;
	NSDictionary* byServerName= nil;
	std::string serverNameReadsAs;
	bool isServerNameShared= false;

	for (NSDictionary* server in [SyphonServerDirectory sharedDirectory].servers)
	{
		const std::string fullName= describeServer(server);

		if (fullName == senderName)
		{
			byFullName= server;
		}
		else if (textOf(server[SyphonServerDescriptionNameKey]) == senderName)
		{
			isServerNameShared= isServerNameShared || (byServerName != nil && fullName != serverNameReadsAs);
			byServerName= server;
			serverNameReadsAs= fullName;
		}
	}

	if (byFullName != nil)
	{
		return byFullName;
	}

	return isServerNameShared ? nil : byServerName;
}
} // namespace

class SyphonCapture::Impl
{
public:
	Impl(std::string senderName, int maxWidth, GpuContext* gpu)
		: m_maxWidth(maxWidth > 0 ? maxWidth : k_maxPictureWidth)
		, m_isOnGpu(gpu != nullptr)
	{
		m_status.senderName= std::move(senderName);

		@autoreleasepool
		{
			// A Syphon client hands its frames over as textures of a device, so
			// a capture into memory has one too.
			if (gpu != nullptr)
			{
				m_device= (__bridge id<MTLDevice>)gpu->getMetalDevice();
				m_queue= (__bridge id<MTLCommandQueue>)gpu->getMetalQueue();
			}
			else
			{
				m_device= MTLCreateSystemDefaultDevice();
			}

			// The directory starts to hear of servers once it is first asked for.
			[SyphonServerDirectory sharedDirectory];
		}
	}

	~Impl()
	{
		@autoreleasepool
		{
			closeClient();
		}
	}

	bool read(bool isNewOnly, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
	{
		@autoreleasepool
		{
			if (m_device == nil)
			{
				m_status.state= CaptureState::failed;
				return false;
			}

			if (m_client != nil && !m_client.isValid)
			{
				closeClient();
			}

			if (m_client == nil && !openClient())
			{
				m_status.state= CaptureState::noSender;
				m_status.width= 0;
				m_status.height= 0;
				return false;
			}

			if (isNewOnly && m_hasRead && !m_client.hasNewFrame)
			{
				return false;
			}

			id<MTLTexture> frame= [m_client newFrameImage];

			if (frame == nil || frame.width == 0 || frame.height == 0)
			{
				// Found, and its first frame has not come.
				if (!m_hasRead)
				{
					m_status.state= CaptureState::starting;
				}

				return false;
			}

			m_status.width= int(frame.width);
			m_status.height= int(frame.height);
			m_status.textureFormat= int(frame.pixelFormat);

			if (m_status.width > m_maxWidth)
			{
				m_status.state= CaptureState::tooWide;
				return false;
			}

			if (!(m_isOnGpu ? readToTexture(frame) : readToMemory(frame, outPixels)))
			{
				return false;
			}

			if (m_isOnGpu)
			{
				outPixels.clear();
			}

			outWidth= m_status.width;
			outHeight= m_status.height;
			m_hasRead= true;
			m_status.state= CaptureState::capturing;
			m_status.picturesCaptured++;
			return true;
		}
	}

	GpuTexture* getTexture() const { return m_texture.texture != nullptr ? const_cast<GpuTexture*>(&m_texture) : nullptr; }
	CaptureStatus getStatus() const { return m_status; }

private:
	bool openClient()
	{
		NSDictionary* server= findServer(m_status.senderName);

		if (server == nil)
		{
			return false;
		}

		m_client= [[SyphonMetalClient alloc] initWithServerDescription:server
																device:m_device
															   options:nil
													   newFrameHandler:nil];
		m_hasRead= false;
		m_status.state= CaptureState::starting;
		return m_client != nil;
	}

	void closeClient()
	{
		if (m_client != nil)
		{
			[m_client stop];
			m_client= nil;
		}

		m_hasRead= false;
	}

	// The frame as RGBA bytes, first row at the top, from the surface's memory
	bool readToMemory(id<MTLTexture> frame, std::vector<uint8_t>& outPixels)
	{
		IOSurfaceRef surface= frame.iosurface;

		if (surface == nullptr || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess)
		{
			return false;
		}

		const size_t width= size_t(m_status.width);
		const size_t height= size_t(m_status.height);
		const auto* base= static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
		const size_t pitch= IOSurfaceGetBytesPerRow(surface);

		outPixels.resize(width * height * 4);

		for (size_t row= 0; row < height; row++)
		{
			const uint8_t* source= base + (height - 1 - row) * pitch;
			uint8_t* out= outPixels.data() + row * width * 4;

			// A surface's bytes are blue, green, red, alpha.
			for (size_t column= 0; column < width; column++)
			{
				out[column * 4]= source[column * 4 + 2];
				out[column * 4 + 1]= source[column * 4 + 1];
				out[column * 4 + 2]= source[column * 4];
				out[column * 4 + 3]= source[column * 4 + 3];
			}
		}

		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
		return true;
	}

	// The frame turned over into a texture of the capture's own, and the card
	// waited for, so the texture holds the frame when this returns
	bool readToTexture(id<MTLTexture> frame)
	{
		if (m_turnPass == nil && !makeTurnPass())
		{
			m_status.state= CaptureState::failed;
			return false;
		}

		if (m_metalTexture == nil || m_texture.width != m_status.width || m_texture.height != m_status.height)
		{
			MTLTextureDescriptor* description=
				[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
																   width:frame.width
																  height:frame.height
															   mipmapped:NO];

			description.usage= MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			description.storageMode= MTLStorageModePrivate;
			m_metalTexture= [m_device newTextureWithDescriptor:description];
			m_texture.texture= (__bridge void*)m_metalTexture;
			m_texture.width= m_status.width;
			m_texture.height= m_status.height;

			if (m_metalTexture == nil)
			{
				m_texture= GpuTexture();
				m_status.state= CaptureState::failed;
				return false;
			}
		}

		MTLRenderPassDescriptor* pass= [MTLRenderPassDescriptor renderPassDescriptor];

		pass.colorAttachments[0].texture= m_metalTexture;
		pass.colorAttachments[0].loadAction= MTLLoadActionDontCare;
		pass.colorAttachments[0].storeAction= MTLStoreActionStore;

		id<MTLCommandBuffer> commands= [m_queue commandBuffer];
		id<MTLRenderCommandEncoder> encoder= [commands renderCommandEncoderWithDescriptor:pass];

		[encoder setRenderPipelineState:m_turnPass];
		[encoder setFragmentTexture:frame atIndex:0];
		[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[encoder endEncoding];
		[commands commit];
		[commands waitUntilCompleted];
		return commands.status == MTLCommandBufferStatusCompleted;
	}

	bool makeTurnPass()
	{
		NSError* failure= nil;
		id<MTLLibrary> library= [m_device newLibraryWithSource:k_turnShaderSource options:nil error:&failure];

		if (library == nil)
		{
			return false;
		}

		MTLRenderPipelineDescriptor* description= [[MTLRenderPipelineDescriptor alloc] init];

		description.vertexFunction= [library newFunctionWithName:@"cornerVertex"];
		description.fragmentFunction= [library newFunctionWithName:@"turnFragment"];
		description.colorAttachments[0].pixelFormat= MTLPixelFormatBGRA8Unorm;
		m_turnPass= [m_device newRenderPipelineStateWithDescriptor:description error:&failure];
		return m_turnPass != nil;
	}

	const int m_maxWidth;
	const bool m_isOnGpu;
	CaptureStatus m_status;

	id<MTLDevice> m_device= nil;
	id<MTLCommandQueue> m_queue= nil;
	SyphonMetalClient* m_client= nil;
	// A frame of this client's has been read
	bool m_hasRead= false;

	id<MTLRenderPipelineState> m_turnPass= nil;
	id<MTLTexture> m_metalTexture= nil;
	GpuTexture m_texture;
};

std::vector<std::string> SyphonCapture::listSenders()
{
	@autoreleasepool
	{
		static bool s_isFirstListing= true;
		SyphonServerDirectory* directory= [SyphonServerDirectory sharedDirectory];

		// A directory that was only now made has asked the servers to say they
		// are there, and their answers come on the main run loop.
		if (s_isFirstListing && [NSThread isMainThread])
		{
			CFRunLoopRunInMode(kCFRunLoopDefaultMode, k_firstListingSeconds, false);
		}

		s_isFirstListing= false;

		std::vector<std::string> names;

		for (NSDictionary* server in directory.servers)
		{
			const std::string name= describeServer(server);
			bool isListed= name.empty();

			for (const std::string& listed : names)
			{
				isListed= isListed || listed == name;
			}

			if (!isListed)
			{
				names.push_back(name);
			}
		}

		return names;
	}
}

SyphonCapture::SyphonCapture(std::string senderName, int maxWidth, GpuContext* gpu)
	: m_impl(std::make_unique<Impl>(std::move(senderName), maxWidth, gpu))
{
}

SyphonCapture::~SyphonCapture()= default;

bool SyphonCapture::capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
{
	return m_impl->read(true, outPixels, outWidth, outHeight);
}

bool SyphonCapture::captureCurrent(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
{
	return m_impl->read(false, outPixels, outWidth, outHeight);
}

GpuTexture* SyphonCapture::getTexture() const { return m_impl->getTexture(); }

CaptureStatus SyphonCapture::getStatus() const { return m_impl->getStatus(); }
} // namespace mikantap::app
