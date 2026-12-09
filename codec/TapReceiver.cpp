#include "TapVideo.h"

#include "Clock.h"
#include "VideoCodec.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace mikantap
{
namespace
{
// Half a second of frames. A decoder further behind than this is not going
// to catch up by being handed more.
constexpr size_t k_maxQueuedFrames= 30;

// How many decoded pictures wait for a caller that takes them in order. The
// editor takes them every frame of its own, so more than this waiting is a
// caller that stopped.
constexpr size_t k_maxHeldPictures= 4;

// How much of each new timing goes into the running average
constexpr double k_timingBlend= 1.0 / 16.0;

class TapReceiverImpl final : public TapReceiver
{
public:
	TapReceiverImpl(Callbacks callbacks, StreamLayout layout)
		: m_callbacks(std::move(callbacks))
		, m_layout(layout)
	{
	}

	// The decode thread goes first, since it calls into the link. Then the
	// link, whose destructor returns once none of its threads is inside a
	// callback. A frame that arrives in between is queued and never decoded.
	~TapReceiverImpl() override
	{
		{
			std::lock_guard<std::mutex> lock(m_queueMutex);
			m_isStopping= true;
		}

		m_queueCondition.notify_all();

		if (m_decodeThread.joinable())
		{
			m_decodeThread.join();
		}

		m_link.reset();
	}

	void open(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings, const ReceiverTestHooks* testHooks)
	{
		ReceiverLink::Callbacks callbacks;

		callbacks.onLobbyReady= [this](const std::string& lobbyCode)
		{
			if (m_callbacks.onLobbyReady)
			{
				m_callbacks.onLobbyReady(lobbyCode);
			}
		};

		callbacks.onTapWaiting= [this](const std::string& displayName)
		{
			if (m_callbacks.onTapWaiting)
			{
				m_callbacks.onTapWaiting(displayName);
			}
		};

		callbacks.onStateChanged= [this](LinkState state)
		{
			if (m_callbacks.onStateChanged)
			{
				m_callbacks.onStateChanged(state);
			}
		};

		callbacks.onMessage= [this](const std::string& message)
		{
			if (m_callbacks.onMessage)
			{
				m_callbacks.onMessage(message);
			}
		};

		// Decoding takes longer than the link's thread can be held for, so
		// the frame is only copied here.
		callbacks.onFrame= [this](const uint8_t* accessUnit, size_t size, const ReceivedFrameInfo& info)
		{
			QueuedFrame frame;

			frame.accessUnit.assign(accessUnit, accessUnit + size);
			frame.info= info;

			{
				std::lock_guard<std::mutex> lock(m_queueMutex);

				if (m_queue.size() >= k_maxQueuedFrames)
				{
					// The frames after a skipped one decode from a picture
					// the decoder never saw, whatever the link says of them.
					m_queue.pop_front();
					m_framesSkipped++;
					m_isQueueBroken= true;
				}

				m_queue.push_back(std::move(frame));
			}

			m_queueCondition.notify_one();
		};

		LinkSettings linkSettings= settings;

		linkSettings.streamFormat= getStreamFormat(m_layout);
		m_link= ReceiverLink::create(std::move(signaling), linkSettings, std::move(callbacks), testHooks);

		// Started once the link is there for it to call.
		m_decodeThread= std::thread([this] { runDecoding(); });
	}

	void accept() override { m_link->accept(); }
	void reject(const std::string& reason) override { m_link->reject(reason); }

	bool takeNewestPicture(bool hasLastFrameIndex, uint32_t lastFrameIndex, RgbaPicture& outPicture) override
	{
		std::lock_guard<std::mutex> lock(m_pictureMutex);

		if (!isNewestNewer(hasLastFrameIndex, lastFrameIndex))
		{
			return false;
		}

		outPicture= m_pictures.back().color;
		forgetAllButNewest();
		return true;
	}

	bool takeNewestClientPicture(bool hasLastFrameIndex, uint32_t lastFrameIndex, ClientPicture& outPicture) override
	{
		std::lock_guard<std::mutex> lock(m_pictureMutex);

		if (!isNewestNewer(hasLastFrameIndex, lastFrameIndex))
		{
			return false;
		}

		outPicture= m_pictures.back();
		forgetAllButNewest();
		return true;
	}

	bool takeNextClientPicture(ClientPicture& outPicture) override
	{
		std::lock_guard<std::mutex> lock(m_pictureMutex);

		if (m_pictures.empty())
		{
			return false;
		}

		// The caller's last picture goes back to be filled again.
		std::swap(outPicture, m_pictures.front());
		recycleOldest();
		return true;
	}

	bool sendMessage(const std::string& message) override { return m_link->sendMessage(message); }

	TapReceiverStats getStats() const override
	{
		TapReceiverStats stats;

		stats.link= m_link->getStats();

		{
			std::lock_guard<std::mutex> lock(m_queueMutex);
			stats.framesSkipped= m_framesSkipped;
		}

		std::lock_guard<std::mutex> lock(m_pictureMutex);
		stats.decodeMs= m_decodeMs;
		stats.pictureWidth= m_pictureWidth;
		stats.pictureHeight= m_pictureHeight;
		stats.decodeErrors= m_decodeErrors;
		stats.picturesDropped= m_picturesDropped;
		return stats;
	}

	// Nothing waits here, so this may be called from inside a callback.
	void close() override { m_link->close(); }

private:
	struct QueuedFrame
	{
		std::vector<uint8_t> accessUnit;
		ReceivedFrameInfo info;
	};

	// A frame the decoder has been given and has not yet returned
	struct FedFrame
	{
		uint32_t frameIndex= 0;
		bool isShowable= false;
		bool hasPublishedIndex= false;
		int64_t publishedIndex= -1;
	};

	// Called with m_pictureMutex held. Frame indices wrap, so newer is a
	// signed distance.
	bool isNewestNewer(bool hasLastFrameIndex, uint32_t lastFrameIndex) const
	{
		return !m_pictures.empty()
			   && !(hasLastFrameIndex && int32_t(m_pictures.back().color.frameIndex - lastFrameIndex) <= 0);
	}

	// Drops the oldest held picture and keeps its storage for the next one
	// decoded. Called with m_pictureMutex held.
	void recycleOldest()
	{
		if (m_sparePictures.size() < k_maxHeldPictures)
		{
			m_sparePictures.push_back(std::move(m_pictures.front()));
		}

		m_pictures.pop_front();
	}

	// Called with m_pictureMutex held
	void forgetAllButNewest()
	{
		while (m_pictures.size() > 1)
		{
			recycleOldest();
		}
	}

	void runDecoding()
	{
		// The decoder is made, used and destroyed on this thread alone.
		std::string error;
		std::unique_ptr<VideoDecoder> decoder= createVideoDecoder(error);
		const bool isDecoderOpen= decoder && decoder->open(error);

		std::deque<FedFrame> fedFrames;
		std::vector<DecodedFrame> decoded;
		ClientPicture unpacked;
		// The last picture handed on, which a repeat is told by
		bool hasLastShown= false;
		FedFrame lastShown;
		int lastShownWidth= 0;
		int lastShownHeight= 0;
		// True from a frame the decoder did not get, or refused, until the
		// next keyframe: what it returns in between is not to be shown. The
		// link is told too, so it asks the tap for that keyframe, but frames
		// it had already handed over still say they can be shown.
		bool isAwaitingKeyframe= false;

		while (true)
		{
			QueuedFrame frame;
			bool wasQueueBroken= false;

			{
				std::unique_lock<std::mutex> lock(m_queueMutex);
				m_queueCondition.wait(lock, [this] { return m_isStopping || !m_queue.empty(); });

				if (m_isStopping)
				{
					return;
				}

				frame= std::move(m_queue.front());
				m_queue.pop_front();

				wasQueueBroken= m_isQueueBroken;
				m_isQueueBroken= false;
			}

			if (wasQueueBroken)
			{
				isAwaitingKeyframe= true;
				m_link->requestKeyframe();
			}

			if (frame.info.isKeyframe)
			{
				isAwaitingKeyframe= false;
			}

			fedFrames.push_back(FedFrame{frame.info.frameIndex, frame.info.isShowable && !isAwaitingKeyframe,
										 frame.info.hasPublishedIndex, frame.info.publishedIndex});

			// A decoder that holds pictures back never holds this many.
			if (fedFrames.size() > k_maxQueuedFrames)
			{
				fedFrames.pop_front();
			}

			decoded.clear();

			const int64_t decodeStart= nowMicros();

			if (!isDecoderOpen
				|| !decoder->decode(frame.accessUnit.data(), frame.accessUnit.size(), frame.info.frameIndex, decoded,
									error))
			{
				// A damaged frame can be refused. The stream carries on
				// from the next keyframe.
				isAwaitingKeyframe= true;
				m_link->requestKeyframe();
				fedFrames.pop_back();

				std::lock_guard<std::mutex> lock(m_pictureMutex);
				m_decodeErrors++;
				continue;
			}

			const double decodeMs= double(nowMicros() - decodeStart) / 1000.0;

			for (const DecodedFrame& picture : decoded)
			{
				FedFrame shown;

				while (!fedFrames.empty())
				{
					const FedFrame fed= fedFrames.front();

					if (int32_t(fed.frameIndex - picture.frameIndex) > 0)
					{
						break;
					}

					fedFrames.pop_front();

					if (fed.frameIndex == picture.frameIndex)
					{
						shown= fed;
						break;
					}
				}

				if (!shown.isShowable)
				{
					continue;
				}

				// The sender sends its last picture again while it has no new
				// one. Under an index that is the picture already here.
				const bool isRepeat= shown.hasPublishedIndex && shown.publishedIndex >= 0 && hasLastShown
									 && lastShown.hasPublishedIndex && lastShown.publishedIndex == shown.publishedIndex
									 && lastShownWidth == picture.width && lastShownHeight == picture.height;

				if (isRepeat)
				{
					continue;
				}

				const bool isUnpacked=
					m_layout == StreamLayout::client
						? unpackClientAtlas(picture.luma.data(), picture.width, picture.chroma.data(), picture.width,
											picture.width, picture.height, unpacked)
						: unpackAtlas(picture.luma.data(), picture.width, picture.chroma.data(), picture.width,
									  picture.width, picture.height, unpacked.color);

				if (!isUnpacked)
				{
					std::lock_guard<std::mutex> lock(m_pictureMutex);
					m_decodeErrors++;
					continue;
				}

				unpacked.color.frameIndex= picture.frameIndex;
				unpacked.hasPublishedIndex= shown.hasPublishedIndex;
				unpacked.publishedIndex= shown.publishedIndex;
				hasLastShown= true;
				lastShown= shown;
				lastShownWidth= picture.width;
				lastShownHeight= picture.height;

				std::lock_guard<std::mutex> lock(m_pictureMutex);

				m_pictureWidth= unpacked.color.width;
				m_pictureHeight= unpacked.color.height;
				m_pictures.push_back(std::move(unpacked));

				if (m_pictures.size() > k_maxHeldPictures)
				{
					recycleOldest();
					m_picturesDropped++;
				}

				// A picture given up earlier lends its storage to the next one.
				unpacked= ClientPicture();

				if (!m_sparePictures.empty())
				{
					unpacked= std::move(m_sparePictures.back());
					m_sparePictures.pop_back();
				}
			}

			std::lock_guard<std::mutex> lock(m_pictureMutex);
			m_decodeMs= m_decodeMs == 0.0 ? decodeMs : m_decodeMs + (decodeMs - m_decodeMs) * k_timingBlend;
		}
	}

	const Callbacks m_callbacks;
	const StreamLayout m_layout;

	mutable std::mutex m_queueMutex;
	std::condition_variable m_queueCondition;
	std::deque<QueuedFrame> m_queue;
	// Frames skipped because the decoder fell behind
	uint64_t m_framesSkipped= 0;
	bool m_isQueueBroken= false;
	bool m_isStopping= false;
	std::thread m_decodeThread;

	// Held only to copy or swap, never while decoding
	mutable std::mutex m_pictureMutex;
	// The pictures not yet taken in order, oldest first, and the storage of
	// ones given up
	std::deque<ClientPicture> m_pictures;
	std::vector<ClientPicture> m_sparePictures;
	int m_pictureWidth= 0;
	int m_pictureHeight= 0;
	uint64_t m_picturesDropped= 0;
	double m_decodeMs= 0.0;
	uint64_t m_decodeErrors= 0;

	// Declared last, so the callbacks it makes find everything above in place.
	std::unique_ptr<ReceiverLink> m_link;
};
} // namespace

std::unique_ptr<TapReceiver> TapReceiver::create(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
												 Callbacks callbacks, const ReceiverTestHooks* testHooks,
												 StreamLayout layout)
{
	auto receiver= std::make_unique<TapReceiverImpl>(std::move(callbacks), layout);
	receiver->open(std::move(signaling), settings, testHooks);
	return receiver;
}
} // namespace mikantap
