#include "CaptureSource.h"

#include "Clock.h"

#include <utility>

// Where a session's pictures come from on Linux: one PipeWire video node, or
// the three a Mikan client publishes its color, depth and shadow on.

namespace mikantap::app
{
namespace
{
// A client may publish wider than a picture can be sent. It is read at its
// own size and fitted afterwards.
constexpr int k_widestClientSender= 8192;

// How long a color frame waits for the depth and shadow published with it
// before it is sent with whatever depth and shadow there is
constexpr int64_t k_setWaitMicros= 50000;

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
			const uint8_t* pixel= row + size_t(x * width / targetWidth) * 4;

			fittedRow[size_t(x) * 4]= pixel[0];
			fittedRow[size_t(x) * 4 + 1]= pixel[1];
			fittedRow[size_t(x) * 4 + 2]= pixel[2];
			fittedRow[size_t(x) * 4 + 3]= pixel[3];
		}
	}

	pixels= std::move(fitted);
	width= targetWidth;
	height= targetHeight;
}

bool holdsSequence(const std::vector<PipeWireCapture::HeldFrame>& frames, int64_t sequence)
{
	for (const PipeWireCapture::HeldFrame& frame : frames)
	{
		if (frame.sequence == sequence)
		{
			return true;
		}
	}

	return false;
}

class NodeSource final : public CaptureSource
{
public:
	NodeSource(const std::string& nodeName, GpuContext* gpu)
		: m_capture(nodeName, 0, {}, gpu)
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
	PipeWireCapture m_capture;
};

// A client stamps the three buffers of a frame with the index it publishes the
// frame under, so the three that go out together are the three it published
// together, whichever of them arrived first.
class ClientNodeSource final : public CaptureSource
{
public:
	ClientNodeSource(const ClientTarget& target, GpuContext* gpu, std::function<void()> onFrameArrived)
		: m_isOnGpu(gpu != nullptr)
		, m_color(target.getSenderPrefix() + "_color", k_widestClientSender, onFrameArrived, gpu)
	{
		if (target.hasDepth)
		{
			m_depth= std::make_unique<PipeWireCapture>(target.getSenderPrefix() + "_depth", k_widestClientSender,
													   onFrameArrived, gpu);
		}

		if (target.hasShadow)
		{
			m_shadow= std::make_unique<PipeWireCapture>(target.getSenderPrefix() + "_shadow", k_widestClientSender,
														onFrameArrived, gpu);
		}
	}

	bool capture(CapturedFrame& inOutFrame) override
	{
		const std::vector<PipeWireCapture::HeldFrame> colors= m_color.getHeldFrames();
		const std::vector<PipeWireCapture::HeldFrame> depths=
			m_depth ? m_depth->getHeldFrames() : std::vector<PipeWireCapture::HeldFrame>();
		const std::vector<PipeWireCapture::HeldFrame> shadows=
			m_shadow ? m_shadow->getHeldFrames() : std::vector<PipeWireCapture::HeldFrame>();

		if (colors.empty())
		{
			return false;
		}

		// The newest color frame whose depth and shadow are here too
		for (size_t index= colors.size(); index > 0; index--)
		{
			const int64_t sequence= colors[index - 1].sequence;

			if ((!m_depth || holdsSequence(depths, sequence)) && (!m_shadow || holdsSequence(shadows, sequence)))
			{
				return captureSet(sequence, true, inOutFrame);
			}
		}

		// None is whole. The others may be an instant behind, so color waits a
		// little. A buffer the client never sends is not waited for longer.
		if (nowMicros() - colors.back().arrivalMicros < k_setWaitMicros)
		{
			return false;
		}

		return captureSet(colors.back().sequence, false, inOutFrame);
	}

	bool tellsPublishedIndex() const override { return true; }
	CaptureStatus getStatus() const override { return m_color.getStatus(); }
	bool isOutOfReach() const override { return false; }

private:
	// Reads the color frame of this sequence, and with it the depth and
	// shadow of the same sequence, or the newest there is of each when the
	// set is not whole
	bool captureSet(int64_t sequence, bool isWhole, CapturedFrame& inOutFrame)
	{
		if (m_depth
			&& (isWhole
					? m_depth->captureFrame(sequence, inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight)
					: m_depth->capture(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight)))
		{
			fit(inOutFrame.depth, inOutFrame.depthWidth, inOutFrame.depthHeight);
		}

		if (m_shadow
			&& (isWhole ? m_shadow->captureFrame(sequence, inOutFrame.shadow, inOutFrame.shadowWidth,
												 inOutFrame.shadowHeight)
						: m_shadow->capture(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight)))
		{
			fit(inOutFrame.shadow, inOutFrame.shadowWidth, inOutFrame.shadowHeight);
		}

		if (!m_color.captureFrame(sequence, inOutFrame.color, inOutFrame.width, inOutFrame.height))
		{
			return false;
		}

		fit(inOutFrame.color, inOutFrame.width, inOutFrame.height);
		// Each texture holds the last frame its capture read, which for a
		// whole set is this one's.
		inOutFrame.colorTexture= m_color.getTexture();
		inOutFrame.depthTexture= m_depth ? m_depth->getTexture() : nullptr;
		inOutFrame.shadowTexture= m_shadow ? m_shadow->getTexture() : nullptr;
		inOutFrame.publishedIndex= m_color.getLastFrame().sequence;
		inOutFrame.arrivalMicros= m_color.getLastFrame().arrivalMicros;
		return true;
	}

	// Pixels in memory are fitted here. A texture is fitted by whoever draws it.
	void fit(std::vector<uint8_t>& pixels, int& width, int& height) const
	{
		if (!m_isOnGpu)
		{
			fitToWidth(pixels, width, height, k_clientFitWidth);
		}
	}

	const bool m_isOnGpu;
	PipeWireCapture m_color;
	std::unique_ptr<PipeWireCapture> m_depth;
	std::unique_ptr<PipeWireCapture> m_shadow;
};
} // namespace

std::vector<std::string> listSenders() { return PipeWireCapture::listSenders(); }

std::unique_ptr<CaptureSource> makeSenderSource(const std::string& senderName, GpuContext* gpu)
{
	return std::make_unique<NodeSource>(senderName, gpu);
}

std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target, GpuContext* gpu,
												std::function<void()> onFrameArrived)
{
	return std::make_unique<ClientNodeSource>(target, gpu, std::move(onFrameArrived));
}
} // namespace mikantap::app
