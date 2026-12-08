#include "SpoutCapture.h"

#include "TapVideo.h"

#include <SpoutDX.h>

#include <utility>

namespace mikantap::app
{
namespace
{
// Spout reads a frame through two staging textures in turn, so the first
// frames after it finds a sender are not yet the sender's.
constexpr int k_settleFrames= 3;

enum class ByteOrder
{
	rgba,
	bgra,
	// Blue, green, red and a fourth byte that is not alpha
	bgrx,
	unsupported,
};

ByteOrder getByteOrder(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return ByteOrder::rgba;
	// A sender that names no format is an old DirectX 9 one, which is BGRA.
	case DXGI_FORMAT_UNKNOWN:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return ByteOrder::bgra;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return ByteOrder::bgrx;
	default:
		return ByteOrder::unsupported;
	}
}

// Puts the bytes of each pixel in RGBA order, in place
void convertToRgba(std::vector<uint8_t>& pixels, ByteOrder order)
{
	if (order == ByteOrder::rgba)
	{
		return;
	}

	for (size_t offset= 0; offset + 3 < pixels.size(); offset+= 4)
	{
		const uint8_t blue= pixels[offset];

		pixels[offset]= pixels[offset + 2];
		pixels[offset + 2]= blue;

		if (order == ByteOrder::bgrx)
		{
			pixels[offset + 3]= 255;
		}
	}
}
} // namespace

const char* describeCaptureState(CaptureState state)
{
	switch (state)
	{
	case CaptureState::noSender:
		return "no sender of that name is running";
	case CaptureState::starting:
		return "starting";
	case CaptureState::capturing:
		return "capturing";
	case CaptureState::tooWide:
		return "the sender is too wide to send";
	case CaptureState::unsupportedFormat:
		return "the sender's texture format is not 8 bits a channel";
	case CaptureState::failed:
		return "Direct3D 11 could not be opened";
	}

	return "unknown";
}

class SpoutCapture::Impl
{
public:
	spoutDX spout;
	bool isOpen= false;
	bool hasFailed= false;
	// What Spout copies into, in the texture's own byte order
	std::vector<uint8_t> buffer;
	ByteOrder byteOrder= ByteOrder::unsupported;
	int newFrames= 0;
};

std::vector<std::string> SpoutCapture::listSenders()
{
	// The sender list lives in shared memory and needs no Direct3D.
	spoutDX spout;
	std::vector<std::string> names;
	const int count= spout.GetSenderCount();

	for (int index= 0; index < count; index++)
	{
		char name[256]= {};

		if (spout.GetSender(index, name, int(sizeof(name))))
		{
			names.push_back(name);
		}
	}

	return names;
}

SpoutCapture::SpoutCapture(std::string senderName, int maxWidth)
	: m_impl(std::make_unique<Impl>())
	, m_maxWidth(maxWidth > 0 ? maxWidth : k_maxPictureWidth)
{
	m_status.senderName= std::move(senderName);
}

SpoutCapture::~SpoutCapture()
{
	if (m_impl->isOpen)
	{
		m_impl->spout.ReleaseReceiver();
		m_impl->spout.CloseDirectX11();
	}
}

bool SpoutCapture::capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
{
	Impl& impl= *m_impl;

	if (impl.hasFailed)
	{
		return false;
	}

	if (!impl.isOpen)
	{
		// Spout makes the device itself. Only then can it move the device to
		// the graphics adapter a sender is on, when that is not this one.
		if (!impl.spout.OpenDirectX11())
		{
			impl.hasFailed= true;
			m_status.state= CaptureState::failed;
			return false;
		}

		impl.spout.SetAdapterAuto(true);

		impl.spout.SetReceiverName(m_status.senderName.c_str());
		impl.isOpen= true;
	}

	// Asked for unflipped RGBA-sized pixels, so the first row that comes back
	// is the texture's first row, which is the top of the picture.
	const bool isConnected= impl.spout.ReceiveImage(impl.buffer.empty() ? nullptr : impl.buffer.data(),
													unsigned(m_status.width), unsigned(m_status.height), false, false);

	if (impl.spout.IsUpdated())
	{
		// The sender is new, or has changed size or format.
		m_status.width= int(impl.spout.GetSenderWidth());
		m_status.height= int(impl.spout.GetSenderHeight());
		m_status.textureFormat= int(impl.spout.GetSenderFormat());
		impl.byteOrder= getByteOrder(impl.spout.GetSenderFormat());
		impl.buffer.assign(size_t(m_status.width) * size_t(m_status.height) * 4, uint8_t(0));
		impl.newFrames= 0;

		if (impl.byteOrder == ByteOrder::unsupported)
		{
			m_status.state= CaptureState::unsupportedFormat;
		}
		else if (m_status.width > m_maxWidth)
		{
			m_status.state= CaptureState::tooWide;
		}
		else
		{
			m_status.state= CaptureState::starting;
		}

		return false;
	}

	if (!isConnected)
	{
		m_status.state= CaptureState::noSender;
		m_status.width= 0;
		m_status.height= 0;
		impl.buffer.clear();
		return false;
	}

	if (impl.buffer.empty() || !impl.spout.IsFrameNew())
	{
		return false;
	}

	if (m_status.state == CaptureState::tooWide || m_status.state == CaptureState::unsupportedFormat)
	{
		return false;
	}

	impl.newFrames++;

	if (impl.newFrames < k_settleFrames)
	{
		return false;
	}

	m_status.state= CaptureState::capturing;
	m_status.picturesCaptured++;

	outPixels= impl.buffer;
	convertToRgba(outPixels, impl.byteOrder);
	outWidth= m_status.width;
	outHeight= m_status.height;
	return true;
}
} // namespace mikantap::app
