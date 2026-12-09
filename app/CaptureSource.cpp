#include "CaptureSource.h"

#include "GpuAtlas.h"

// Where a session's pictures come from on Windows: Spout senders.

#include <cstring>
#include <utility>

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
	std::vector<size_t> sourceOffsets(static_cast<size_t>(targetWidth));

	for (int x= 0; x < targetWidth; x++)
	{
		sourceOffsets[size_t(x)]= size_t(x * width / targetWidth) * 4;
	}

	for (int y= 0; y < targetHeight; y++)
	{
		const uint8_t* row= pixels.data() + size_t(y * height / targetHeight) * size_t(width) * 4;
		uint8_t* fittedRow= fitted.data() + size_t(y) * size_t(targetWidth) * 4;

		for (int x= 0; x < targetWidth; x++)
		{
			std::memcpy(fittedRow + size_t(x) * 4, row + sourceOffsets[size_t(x)], 4);
		}
	}

	pixels= std::move(fitted);
	width= targetWidth;
	height= targetHeight;
}

class SpoutSenderSource final : public CaptureSource
{
public:
	SpoutSenderSource(const std::string& senderName, GpuContext* gpu)
		: m_capture(senderName, 0, gpu != nullptr ? gpu->getDevice() : nullptr)
		, m_isOnGpu(gpu != nullptr)
	{
	}

	bool capture(CapturedFrame& inOutFrame) override
	{
		if (m_isOnGpu)
		{
			return m_capture.captureTexture(inOutFrame.colorTexture, inOutFrame.width, inOutFrame.height);
		}

		return m_capture.capture(inOutFrame.color, inOutFrame.width, inOutFrame.height);
	}

	CaptureStatus getStatus() const override { return m_capture.getStatus(); }
	bool isOutOfReach() const override { return m_capture.isOutOfReach(); }

private:
	SpoutCapture m_capture;
	const bool m_isOnGpu;
};

class ClientSource final : public CaptureSource
{
public:
	ClientSource(const ClientTarget& target, GpuContext* gpu)
		: m_color(target.getSenderPrefix() + "_color", k_widestClientSender,
				  gpu != nullptr ? gpu->getDevice() : nullptr)
		, m_isOnGpu(gpu != nullptr)
	{
		ID3D11Device* device= gpu != nullptr ? gpu->getDevice() : nullptr;

		if (target.hasDepth)
		{
			m_depth= std::make_unique<SpoutCapture>(target.getSenderPrefix() + "_depth", k_widestClientSender, device);
		}

		if (target.hasShadow)
		{
			m_shadow=
				std::make_unique<SpoutCapture>(target.getSenderPrefix() + "_shadow", k_widestClientSender, device);
		}
	}

	bool capture(CapturedFrame& inOutFrame) override
	{
		if (m_isOnGpu)
		{
			// Depth and shadow first, as below. Nothing is fitted: the three
			// stay the textures the client published.
			if (m_depth)
			{
				m_depth->captureTexture(inOutFrame.depthTexture, inOutFrame.depthWidth, inOutFrame.depthHeight);
			}

			if (m_shadow)
			{
				m_shadow->captureTexture(inOutFrame.shadowTexture, inOutFrame.shadowWidth, inOutFrame.shadowHeight);
			}

			return m_color.captureTexture(inOutFrame.colorTexture, inOutFrame.width, inOutFrame.height);
		}

		// Depth and shadow first, so the color that closes a frame is never
		// older than the two it is sent with.
		if (m_depth && m_depth->capture(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight))
		{
			fitToWidth(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight, k_clientFitWidth);
		}

		if (m_shadow && m_shadow->capture(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight))
		{
			fitToWidth(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight, k_clientFitWidth);
		}

		if (!m_color.capture(inOutFrame.color, inOutFrame.width, inOutFrame.height))
		{
			return false;
		}

		fitToWidth(inOutFrame.color, inOutFrame.width, inOutFrame.height, k_clientFitWidth);
		return true;
	}

	CaptureStatus getStatus() const override { return m_color.getStatus(); }
	bool isOutOfReach() const override { return m_color.isOutOfReach(); }

private:
	SpoutCapture m_color;
	std::unique_ptr<SpoutCapture> m_depth;
	std::unique_ptr<SpoutCapture> m_shadow;
	const bool m_isOnGpu;
};
} // namespace

std::vector<std::string> listSenders() { return SpoutCapture::listSenders(); }

std::unique_ptr<CaptureSource> makeSenderSource(const std::string& senderName, GpuContext* gpu)
{
	return std::make_unique<SpoutSenderSource>(senderName, gpu);
}

std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target, GpuContext* gpu,
												std::function<void()> onFrameArrived)
{
	// A Spout sender tells nobody when it has a new frame.
	(void)onFrameArrived;
	return std::make_unique<ClientSource>(target, gpu);
}
} // namespace mikantap::app
