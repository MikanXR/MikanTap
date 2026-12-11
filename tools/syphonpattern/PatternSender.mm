#include "PatternSender.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Syphon/SyphonMetalServer.h>

namespace mikantap
{
namespace
{
class PatternSenderImpl final : public PatternSender
{
public:
	~PatternSenderImpl() override
	{
		@autoreleasepool
		{
			for (const Server& server : m_servers)
			{
				[server.syphon stop];
			}
		}
	}

	bool open(const std::vector<PatternServer>& servers, std::string& error)
	{
		@autoreleasepool
		{
			m_device= MTLCreateSystemDefaultDevice();
			m_queue= [m_device newCommandQueue];

			if (m_queue == nil)
			{
				error= "this machine has no Metal device";
				return false;
			}

			for (const PatternServer& wanted : servers)
			{
				MTLTextureDescriptor* description=
					[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
																	   width:NSUInteger(wanted.width)
																	  height:NSUInteger(wanted.height)
																   mipmapped:NO];
				Server server;

				description.usage= MTLTextureUsageShaderRead;
				description.storageMode= MTLStorageModeShared;
				server.texture= [m_device newTextureWithDescriptor:description];
				server.syphon= [[SyphonMetalServer alloc] initWithName:@(wanted.name.c_str())
																device:m_device
															   options:nil];

				if (server.texture == nil || server.syphon == nil)
				{
					error= "the Syphon server " + wanted.name + " could not be started";
					return false;
				}

				m_servers.push_back(server);
			}

			return true;
		}
	}

	void publish(const std::vector<const uint8_t*>& pixels) override
	{
		@autoreleasepool
		{
			id<MTLCommandBuffer> commands= [m_queue commandBuffer];

			for (size_t index= 0; index < m_servers.size() && index < pixels.size(); index++)
			{
				id<MTLTexture> texture= m_servers[index].texture;

				[texture replaceRegion:MTLRegionMake2D(0, 0, texture.width, texture.height)
						   mipmapLevel:0
							 withBytes:pixels[index]
						   bytesPerRow:texture.width * 4];
				// A surface's first row is the bottom of the picture, and the
				// texture's is the top.
				[m_servers[index].syphon publishFrameTexture:texture
											 onCommandBuffer:commands
												 imageRegion:NSMakeRect(0, 0, texture.width, texture.height)
													 flipped:YES];
			}

			[commands commit];
			[commands waitUntilCompleted];
		}
	}

	int countStreaming() override
	{
		int count= 0;

		for (const Server& server : m_servers)
		{
			count+= server.syphon.hasClients ? 1 : 0;
		}

		return count;
	}

private:
	struct Server
	{
		SyphonMetalServer* syphon= nil;
		id<MTLTexture> texture= nil;
	};

	id<MTLDevice> m_device= nil;
	id<MTLCommandQueue> m_queue= nil;
	std::vector<Server> m_servers;
};
} // namespace

std::unique_ptr<PatternSender> PatternSender::create(const std::vector<PatternServer>& servers, std::string& error)
{
	auto sender= std::make_unique<PatternSenderImpl>();

	if (!sender->open(servers, error))
	{
		return nullptr;
	}

	return sender;
}
} // namespace mikantap
