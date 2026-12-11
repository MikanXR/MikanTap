#include "TapWindow.h"

#include "TapPanels.h"
#include "TapTheme.h"

#include <imgui.h>
#include <imgui_impl_metal.h>
#include <imgui_impl_osx.h>

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cstdio>
#include <string>
#include <vector>

// MikanTap's window on macOS: an AppKit window drawn with Metal.

// Hears of the window closing, of the application being told to quit, and of
// the window changing size
@interface MikanTapWindowDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic) BOOL isClosed;
@property(nonatomic, copy) void (^onResize)(void);
@end

@implementation MikanTapWindowDelegate
// The loop closes the window itself, once the session has ended.
- (BOOL)windowShouldClose:(NSWindow*)sender
{
	self.isClosed= YES;
	return NO;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
	self.isClosed= YES;
	return NSTerminateCancel;
}

- (void)windowDidResize:(NSNotification*)notification
{
	if (self.onResize != nil)
	{
		self.onResize();
	}
}
@end

// A view whose layer Metal draws into
@interface MikanTapView : NSView
@end

@implementation MikanTapView
- (CALayer*)makeBackingLayer
{
	return [CAMetalLayer layer];
}

- (BOOL)wantsUpdateLayer
{
	return YES;
}

- (BOOL)acceptsFirstResponder
{
	return YES;
}
@end

namespace mikantap::app
{
namespace
{
// In points, which a Retina display draws with two pixels each
constexpr int k_windowWidth= 720;
constexpr int k_windowHeight= 820;

// The captured picture, as a texture ImGui can draw
class PreviewTexture : public PreviewSurface
{
public:
	explicit PreviewTexture(id<MTLDevice> device)
		: m_device(device)
	{
	}

	void update(const std::vector<uint8_t>& pixels, int width, int height) override
	{
		if (width <= 0 || height <= 0 || pixels.size() < size_t(width) * size_t(height) * 4)
		{
			return;
		}

		if (width != m_width || height != m_height)
		{
			MTLTextureDescriptor* description=
				[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
																   width:NSUInteger(width)
																  height:NSUInteger(height)
															   mipmapped:NO];

			description.usage= MTLTextureUsageShaderRead;
			m_texture= [m_device newTextureWithDescriptor:description];
			m_width= m_texture != nil ? width : 0;
			m_height= m_texture != nil ? height : 0;
		}

		// The first row given is the first row of the texture, which ImGui draws
		// at the top
		[m_texture replaceRegion:MTLRegionMake2D(0, 0, NSUInteger(width), NSUInteger(height))
					 mipmapLevel:0
					   withBytes:pixels.data()
					 bytesPerRow:NSUInteger(width) * 4];
	}

	void clear() override
	{
		m_texture= nil;
		m_width= 0;
		m_height= 0;
	}

	// ImGui's Metal backend takes a texture's id to be the texture.
	ImTextureID getTextureId() const override { return ImTextureID(intptr_t((__bridge void*)m_texture)); }
	int getWidth() const override { return m_width; }
	int getHeight() const override { return m_height; }

private:
	id<MTLDevice> m_device= nil;
	id<MTLTexture> m_texture= nil;
	int m_width= 0;
	int m_height= 0;
};

// What one frame of the window is drawn with
struct WindowFrame
{
	MikanTapView* view= nil;
	CAMetalLayer* layer= nil;
	id<MTLCommandQueue> queue= nil;
	MTLRenderPassDescriptor* pass= nil;
	TapPanels* panels= nullptr;
	bool isDrawing= false;

	void draw()
	{
		// A change of size is heard of inside AppKit's own handling of the
		// drag, which a frame in progress never is.
		if (isDrawing)
		{
			return;
		}

		isDrawing= true;

		@autoreleasepool
		{
			const CGFloat scale= view.window.backingScaleFactor;
			const CGSize size= view.bounds.size;

			layer.contentsScale= scale;
			layer.drawableSize= CGSizeMake(size.width * scale, size.height * scale);

			id<CAMetalDrawable> drawable= [layer nextDrawable];

			if (drawable != nil)
			{
				pass.colorAttachments[0].texture= drawable.texture;

				ImGui_ImplMetal_NewFrame(pass);
				ImGui_ImplOSX_NewFrame(view);
				ImGui::NewFrame();

				panels->draw();

				ImGui::Render();

				id<MTLCommandBuffer> commands= [queue commandBuffer];
				id<MTLRenderCommandEncoder> encoder= [commands renderCommandEncoderWithDescriptor:pass];

				ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), commands, encoder);
				[encoder endEncoding];
				[commands presentDrawable:drawable];
				[commands commit];

				// The panels pulled out of the main window, each an OS window of its own
				if ((ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0)
				{
					ImGui::UpdatePlatformWindows();
					ImGui::RenderPlatformWindowsDefault();
				}
			}
		}

		isDrawing= false;
	}
};

// The menu bar's one menu, which holds what every macOS program has there
void makeMenuBar()
{
	NSMenu* bar= [[NSMenu alloc] init];
	NSMenuItem* appItem= [[NSMenuItem alloc] init];
	NSMenu* appMenu= [[NSMenu alloc] init];

	[appMenu addItemWithTitle:@"Hide MikanTap" action:@selector(hide:) keyEquivalent:@"h"];
	[appMenu addItem:[NSMenuItem separatorItem]];
	[appMenu addItemWithTitle:@"Quit MikanTap" action:@selector(terminate:) keyEquivalent:@"q"];
	appItem.submenu= appMenu;
	[bar addItem:appItem];
	NSApp.mainMenu= bar;
}

int failToOpen(const char* what)
{
	std::fprintf(stderr, "MikanTap's window could not be opened: %s\n", what);
	std::fprintf(stderr, "MikanTap --headless runs with no window. MikanTap --help lists its options.\n");
	return 1;
}

int runWindowLoop()
{
	@autoreleasepool
	{
		id<MTLDevice> device= MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> queue= [device newCommandQueue];

		if (queue == nil)
		{
			return failToOpen("this machine has no Metal device");
		}

		MikanTapWindowDelegate* delegate= [[MikanTapWindowDelegate alloc] init];

		[NSApplication sharedApplication];
		// Started from a terminal the program is still one with a window and a
		// place in the Dock.
		[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
		NSApp.delegate= delegate;
		makeMenuBar();

		const NSWindowStyleMask style= NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
									   | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
		NSWindow* window= [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, k_windowWidth, k_windowHeight)
													  styleMask:style
														backing:NSBackingStoreBuffered
														  defer:NO];
		MikanTapView* view= [[MikanTapView alloc] initWithFrame:NSMakeRect(0, 0, k_windowWidth, k_windowHeight)];

		view.wantsLayer= YES;
		window.title= @"MikanTap";
		window.delegate= delegate;
		window.releasedWhenClosed= NO;
		window.contentView= view;
		[window center];

		CAMetalLayer* layer= (CAMetalLayer*)view.layer;

		layer.device= device;
		layer.pixelFormat= MTLPixelFormatBGRA8Unorm;

		[NSApp finishLaunching];
		[window makeKeyAndOrderFront:nil];
		[NSApp activateIgnoringOtherApps:YES];

		PreviewTexture preview(device);
		// Metal has no context for a thread to hold, so a session is given none
		// to have let go of.
		TapPanels panels(preview);

		// ImGui keeps a pointer to the file name, which lives as long as the panels.
		const std::string& iniPath= panels.getLayoutPath();

		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGuiIO& io= ImGui::GetIO();
		io.IniFilename= iniPath.empty() ? nullptr : iniPath.c_str();
		io.ConfigFlags|= ImGuiConfigFlags_NavEnableKeyboard;
		// Both are set before the first frame, which is when the saved layout and
		// the pulled-out panels' windows are read back
		io.ConfigFlags|= ImGuiConfigFlags_DockingEnable;
		io.ConfigFlags|= ImGuiConfigFlags_ViewportsEnable;
		// A drag that starts on the picture moves nothing
		io.ConfigWindowsMoveFromTitleBarOnly= true;

		// Sizes are in points here, and the display's own scale is the
		// framebuffer's, so the style stays as it was authored.
		applyTapStyle();
		loadTapFont();

		ImGui_ImplOSX_Init(view);
		ImGui_ImplMetal_Init(device);

		WindowFrame frame;

		frame.view= view;
		frame.layer= layer;
		frame.queue= queue;
		frame.pass= [MTLRenderPassDescriptor renderPassDescriptor];
		frame.pass.colorAttachments[0].loadAction= MTLLoadActionClear;
		frame.pass.colorAttachments[0].storeAction= MTLStoreActionStore;
		frame.pass.colorAttachments[0].clearColor= MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
		frame.panels= &panels;

		// While its edge is dragged the window's events are AppKit's own to
		// handle, and the loop below waits. The window is drawn from here then.
		WindowFrame* framePointer= &frame;

		delegate.onResize= ^{
			framePointer->draw();
		};

		while (!delegate.isClosed)
		{
			@autoreleasepool
			{
				NSEvent* event= nil;

				while ((event= [NSApp nextEventMatchingMask:NSEventMaskAny
												  untilDate:nil
													 inMode:NSDefaultRunLoopMode
													dequeue:YES])
					   != nil)
				{
					[NSApp sendEvent:event];
				}

				// A window nobody can see is given no drawable to wait on.
				if (window.isMiniaturized || (window.occlusionState & NSWindowOcclusionStateVisible) == 0)
				{
					[NSThread sleepForTimeInterval:0.01];
					continue;
				}

				frame.draw();
			}
		}

		delegate.onResize= nil;
		panels.close();

		ImGui_ImplMetal_Shutdown();
		ImGui_ImplOSX_Shutdown();
		ImGui::DestroyContext();

		[window close];
		return 0;
	}
}
} // namespace

int runTapWindow() { return runWindowLoop(); }
} // namespace mikantap::app
