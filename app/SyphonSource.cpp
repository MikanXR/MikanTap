#include "CaptureSource.h"

#include <cstring>
#include <utility>

// Where a session's pictures come from on macOS: one Syphon server, or the
// three a Mikan client publishes its color, depth and shadow on.

namespace mikantap::app
{
namespace
{
// A client may publish wider than a picture can be sent. It is read at its
// own size and fitted afterwards.
constexpr int k_widestClientSender= 8192;

// Fits a buffer to targetWidth by dropping samples, which keeps a depth a
// depth some pixel had. Does nothing to a buffer that is narrow enough.
void fitToWidth(std::vector<uint8_t>& pixels, int& width, int& height, int targetWidth)
{
	if (width <= targetWidth || width <= 0 || height <= 0)
	{
		return;
	}

	const int targetHeight= height * targetWidth / width;
	std::vector<uint8_t> fitted(size_t(targetWidth) * size_t(targetHeight) * 4);

	for (int y= 0; y < targetHeight; y++)
	{
		const uint8_t* row= pixels.data() + size_t(y * height / targetHeight) * size_t(width) * 4;
		uint8_t* fittedRow= fitted.data() + size_t(y) * size_t(targetWidth) * 4;

		for (int x= 0; x < targetWidth; x++)
		{
			std::memcpy(fittedRow + size_t(x) * 4, row + size_t(x * width / targetWidth) * 4, 4);
		}
	}

	pixels= std::move(fitted);
	width= targetWidth;
	height= targetHeight;
}

class ServerSource final : public CaptureSource
{
public:
	ServerSource(const std::string& senderName, GpuContext* gpu)
		: m_capture(senderName, 0, gpu)
	{
	}

	bool capture(CapturedFrame& inOutFrame) override
	{
		if (!m_capture.capture(inOutFrame.color, inOutFrame.width, inOutFrame.height))
		{
			return false;
		}

		inOutFrame.colorTexture= m_capture.getTexture();
		return true;
	}

	CaptureStatus getStatus() const override { return m_capture.getStatus(); }
	bool isOutOfReach() const override { return false; }

private:
	SyphonCapture m_capture;
};

// A Syphon server says nothing of which frame it holds, so the three are read
// when the client says it has published, as they stand then.
class ClientServerSource final : public CaptureSource
{
public:
	ClientServerSource(const ClientTarget& target, GpuContext* gpu)
		: m_isOnGpu(gpu != nullptr)
		, m_color(target.getSenderPrefix() + "_color", k_widestClientSender, gpu)
	{
		if (target.hasDepth)
		{
			m_depth= std::make_unique<SyphonCapture>(target.getSenderPrefix() + "_depth", k_widestClientSender, gpu);
		}

		if (target.hasShadow)
		{
			m_shadow= std::make_unique<SyphonCapture>(target.getSenderPrefix() + "_shadow", k_widestClientSender, gpu);
		}
	}

	bool capture(CapturedFrame& inOutFrame) override
	{
		// Depth and shadow first, so the color that closes a frame is never
		// older than the two it is sent with.
		if (m_depth && m_depth->captureCurrent(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight))
		{
			fit(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight);
			inOutFrame.depthTexture= m_depth->getTexture();
		}

		if (m_shadow && m_shadow->captureCurrent(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight))
		{
			fit(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight);
			inOutFrame.shadowTexture= m_shadow->getTexture();
		}

		if (!m_color.captureCurrent(inOutFrame.color, inOutFrame.width, inOutFrame.height))
		{
			return false;
		}

		fit(inOutFrame.color, inOutFrame.width, inOutFrame.height);
		inOutFrame.colorTexture= m_color.getTexture();
		return true;
	}

	CaptureStatus getStatus() const override { return m_color.getStatus(); }
	bool isOutOfReach() const override { return false; }

private:
	// Pixels in memory are fitted here. A texture is fitted by whoever draws it.
	void fit(std::vector<uint8_t>& pixels, int& width, int& height) const
	{
		if (!m_isOnGpu)
		{
			fitToWidth(pixels, width, height, k_clientFitWidth);
		}
	}

	const bool m_isOnGpu;
	SyphonCapture m_color;
	std::unique_ptr<SyphonCapture> m_depth;
	std::unique_ptr<SyphonCapture> m_shadow;
};
} // namespace

std::vector<std::string> listSenders() { return SyphonCapture::listSenders(); }

std::unique_ptr<CaptureSource> makeSenderSource(const std::string& senderName, GpuContext* gpu)
{
	return std::make_unique<ServerSource>(senderName, gpu);
}

std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target, GpuContext* gpu,
												std::function<void()> onFrameArrived)
{
	// A Syphon client could tell of a frame's arrival, but not of which frame
	// it is, so the client's own word is waited for.
	(void)onFrameArrived;
	return std::make_unique<ClientServerSource>(target, gpu);
}
} // namespace mikantap::app
