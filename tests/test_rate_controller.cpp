#include "ArrivalTimes.h"
#include "Check.h"
#include "RateController.h"
#include "SenderRate.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>

using mikantap::ArrivalTimes;
using mikantap::RateController;
using mikantap::SenderRate;

namespace
{
constexpr int64_t k_tickMicros= int64_t(RateController::k_tickMs) * 1000;
constexpr int k_fps= 60;
constexpr int64_t k_frameMicros= 1000000 / k_fps;
// The two ends' clocks are unrelated, so the sender's is set far from this one.
constexpr int64_t k_clockOffset= 5000000000ll;
constexpr int64_t k_linkTransit= 20000;

// A sender that follows the controller's target and a link with a transit
// time the test chooses, stepped a tick at a time.
class Simulation
{
public:
	Simulation()
		: m_controller(RateController::Settings())
	{
	}

	// Extra transit for a frame sent at this time, on top of the link's own
	std::function<int64_t(int64_t sendTime)> extraTransit= [](int64_t) { return int64_t(0); };

	// Whether the sender sends at this time at all
	std::function<bool(int64_t sendTime)> isSending= [](int64_t) { return true; };

	// How long a frame that arrived at this time waits to be handed on, as
	// one held behind a missing packet does
	std::function<int64_t(int64_t arrivalTime)> handOffDelay= [](int64_t) { return int64_t(0); };

	// True times each frame from when it was handed on, as a controller
	// placed after the reorder buffer would see it.
	bool timeAtHandOff= false;

	void run(int ticks)
	{
		for (int tick= 0; tick < ticks; tick++)
		{
			const int64_t tickEnd= m_now + k_tickMicros;

			for (; m_nextSendTime < tickEnd; m_nextSendTime+= k_frameMicros)
			{
				if (!isSending(m_nextSendTime))
				{
					continue;
				}

				Frame frame;
				frame.sendMicros= m_nextSendTime + k_clockOffset;
				frame.arrivalMicros= m_nextSendTime + k_linkTransit + extraTransit(m_nextSendTime);
				// Frames are handed on in order, so one never passes the one before.
				frame.handOffMicros=
					std::max(frame.arrivalMicros + handOffDelay(frame.arrivalMicros), m_lastHandOffMicros);
				m_lastHandOffMicros= frame.handOffMicros;
				frame.bytes= size_t(m_targetKbps * 1000.0 / 8.0 / double(k_fps));
				m_inFlight.push_back(frame);
			}

			// Frames reach the controller when they are handed on.
			for (auto frame= m_inFlight.begin(); frame != m_inFlight.end();)
			{
				if (frame->handOffMicros < tickEnd)
				{
					m_controller.addFrame(frame->sendMicros,
										  timeAtHandOff ? frame->handOffMicros : frame->arrivalMicros, frame->bytes);
					m_packets+= 1 + frame->bytes / 1200;
					frame= m_inFlight.erase(frame);
				}
				else
				{
					++frame;
				}
			}

			m_now= tickEnd;
			m_targetKbps= double(m_controller.tick(m_now, m_packets, 0)) / 1000.0;
		}
	}

	double targetKbps() const { return m_targetKbps; }
	uint64_t backoffs() const { return m_controller.backoffs(); }
	bool areResendsUseless() const { return m_controller.areResendsUseless(); }

private:
	struct Frame
	{
		int64_t sendMicros= 0;
		int64_t arrivalMicros= 0;
		int64_t handOffMicros= 0;
		size_t bytes= 0;
	};

	RateController m_controller;
	int64_t m_now= 1000000;
	int64_t m_nextSendTime= 1000000;
	double m_targetKbps= double(RateController::Settings().startKbps);
	uint64_t m_packets= 0;
	int64_t m_lastHandOffMicros= 0;
	std::deque<Frame> m_inFlight;
};

void testGrowsOnCleanStream()
{
	Simulation simulation;

	simulation.run(80);

	CHECK(simulation.backoffs() == 0);
	CHECK(simulation.targetKbps() >= double(RateController::Settings().ceilingKbps) - 1.0);
	CHECK(!simulation.areResendsUseless());
}

void testBacksOffOnRisingTransit()
{
	Simulation simulation;

	simulation.run(30);

	const double before= simulation.targetKbps();

	CHECK(simulation.backoffs() == 0);
	CHECK(before > double(RateController::Settings().startKbps));

	// From second 4 a queue builds: each frame takes 2 ms longer than the last.
	const int64_t queueStart= 4000000;

	simulation.extraTransit= [queueStart](int64_t sendTime)
	{ return sendTime < queueStart ? int64_t(0) : (sendTime - queueStart) / k_frameMicros * 2000; };

	simulation.run(20);

	CHECK(simulation.backoffs() >= 1);
	CHECK(simulation.targetKbps() < before);
}

// For a quarter of each second every frame loses a packet that never comes
// back, so each waits 100 ms to be given up on. They all arrived on time.
int64_t heldBehindMissingPacket(int64_t arrivalTime) { return arrivalTime % 1000000 < 250000 ? 100000 : 0; }

void testHoldBehindMissingPacketIsNotAQueue()
{
	{
		Simulation simulation;

		simulation.handOffDelay= heldBehindMissingPacket;
		simulation.run(80);

		// Timed from when each frame's last packet came off the link, the
		// stream is as clean as one with no loss.
		CHECK(simulation.backoffs() == 0);
		CHECK(simulation.targetKbps() >= double(RateController::Settings().ceilingKbps) - 1.0);
	}

	{
		// The same stream timed from the hand-off reads as a queue 100 ms
		// deep, which is the mistake the arrival time avoids.
		Simulation simulation;

		simulation.handOffDelay= heldBehindMissingPacket;
		simulation.timeAtHandOff= true;
		simulation.run(80);

		CHECK(simulation.backoffs() >= 1);
	}
}

void testHalvesWhenStarved()
{
	Simulation simulation;

	simulation.run(30);

	// Nothing is sent from second 4 on. A gap of a tick or two means
	// nothing. At 300 ms the rate is halved.
	simulation.isSending= [](int64_t sendTime) { return sendTime < 4000000; };

	double before= simulation.targetKbps();
	int quietTicks= 0;

	while (simulation.backoffs() == 0 && quietTicks < 10)
	{
		CHECK(!simulation.areResendsUseless());
		before= simulation.targetKbps();
		simulation.run(1);
		quietTicks++;
	}

	CHECK(quietTicks >= 3 && quietTicks <= 5);
	CHECK(simulation.backoffs() == 1);
	CHECK(simulation.targetKbps() <= before * 0.5 + 1.0);
	CHECK(simulation.targetKbps() >= before * 0.5 - 1.0);
	// A retransmission asked for now would be wasted.
	CHECK(simulation.areResendsUseless());

	// It keeps halving while nothing arrives, down to the floor.
	simulation.run(100);
	CHECK(simulation.targetKbps() == double(RateController::Settings().floorKbps));
}

void testArrivalTimes()
{
	int64_t arrival= 0;

	{
		// A frame whose packets drain slowly through a bottleneck is timed
		// by its last packet, so its own drain time is in the reading.
		ArrivalTimes times;

		times.note(9000, 10, 1000, false);
		times.note(9000, 11, 6000, false);
		times.note(9000, 12, 11000, false);
		times.note(9000, 13, 17000, false);

		CHECK(times.take(9000, arrival) && arrival == 17000);
	}

	{
		// A packet lost from the middle comes back as a retransmission long
		// after the rest. The frame is still timed by its last packet's
		// first pass, so the wait is not in the reading.
		ArrivalTimes times;

		times.note(9000, 10, 1000, false);
		times.note(9000, 11, 1100, false);
		times.note(9000, 13, 1300, false);
		times.note(9000, 12, 61000, true);

		CHECK(times.take(9000, arrival) && arrival == 1300);
	}

	{
		// The last packet itself only arrives as a retransmission. The time
		// is that of the highest-numbered packet that got through at first.
		ArrivalTimes times;

		times.note(9000, 10, 1000, false);
		times.note(9000, 11, 1100, false);
		times.note(9000, 12, 1200, false);
		times.note(10500, 14, 17800, false);
		times.note(9000, 13, 30000, true);

		CHECK(times.take(9000, arrival) && arrival == 1200);
		CHECK(times.take(10500, arrival) && arrival == 17800);
	}

	{
		// Packets that pass each other on the way: the highest-numbered
		// one sets the time, whenever it came.
		ArrivalTimes times;

		times.note(9000, 10, 1000, false);
		times.note(9000, 12, 1100, false);
		times.note(9000, 11, 1500, false);

		CHECK(times.take(9000, arrival) && arrival == 1100);
	}

	{
		// The numbering wraps in the middle of a frame.
		ArrivalTimes times;

		times.note(9000, 65534, 1000, false);
		times.note(9000, 65535, 2000, false);
		times.note(9000, 0, 3000, false);
		times.note(9000, 1, 4000, false);

		CHECK(times.take(9000, arrival) && arrival == 4000);
	}

	{
		// A frame that arrived only as retransmissions keeps the first of
		// them, and a first-pass packet that follows takes over.
		ArrivalTimes times;

		times.note(9000, 10, 50000, true);
		times.note(9000, 11, 51000, true);
		times.note(12000, 20, 60000, true);
		times.note(12000, 21, 60500, false);

		CHECK(times.take(9000, arrival) && arrival == 50000);
		CHECK(times.take(12000, arrival) && arrival == 60500);
	}

	{
		ArrivalTimes times;

		times.note(9000, 10, 100, false);
		times.note(10500, 11, 16700, false);
		times.note(12000, 12, 33400, false);

		// Taking a frame forgets the frames before it, which will never come.
		CHECK(times.take(12000, arrival) && arrival == 33400);
		CHECK(!times.take(10500, arrival));
		CHECK(times.size() == 0);
		CHECK(!times.take(777, arrival));

		// A stream of frames that never come out does not grow without limit.
		for (uint32_t index= 0; index < 5000; index++)
		{
			times.note(index, uint16_t(index), int64_t(index), false);
		}

		CHECK(times.size() <= 1024);
	}
}

// The two properties together, from packets to the controller's verdict: a
// stream at a steady rate, each frame three packets, timed by ArrivalTimes.
//   drainMicros  how long a frame's packets take to trickle in after the first
//   isLossy      for a quarter of each second the middle packet of every
//                frame is lost, and comes back 80 ms later as a retransmission
uint64_t backoffsWithPackets(int64_t (*drainMicros)(int64_t sendTime), bool isLossy)
{
	RateController controller{RateController::Settings()};
	ArrivalTimes times;

	struct Pending
	{
		uint32_t rtpTimestamp;
		int64_t sendMicros;
		int64_t handOffMicros;
	};

	std::deque<Pending> pending;
	uint16_t sequence= 0;
	uint32_t rtpTimestamp= 0;
	uint64_t packets= 0;
	int64_t now= 1000000;
	int64_t nextSendTime= now;
	int64_t lastHandOff= 0;

	for (int tick= 0; tick < 80; tick++)
	{
		const int64_t tickEnd= now + k_tickMicros;

		for (; nextSendTime < tickEnd; nextSendTime+= k_frameMicros)
		{
			const int64_t first= nextSendTime + k_linkTransit;
			const int64_t drain= drainMicros(nextSendTime);
			const bool isMiddleLost= isLossy && nextSendTime % 1000000 < 250000;
			const int64_t last= first + drain;
			const int64_t resent= first + 80000;

			rtpTimestamp+= 1500;
			times.note(rtpTimestamp, sequence, first, false);

			if (!isMiddleLost)
			{
				times.note(rtpTimestamp, uint16_t(sequence + 1), first + drain / 2, false);
			}

			times.note(rtpTimestamp, uint16_t(sequence + 2), last, false);

			if (isMiddleLost)
			{
				times.note(rtpTimestamp, uint16_t(sequence + 1), resent, true);
			}

			sequence= uint16_t(sequence + 3);
			packets+= 3;

			// The frame is whole when its last packet is in, and is handed
			// on in order behind the frames before it.
			lastHandOff= std::max(isMiddleLost ? resent : last, lastHandOff);
			pending.push_back(Pending{rtpTimestamp, nextSendTime + k_clockOffset, lastHandOff});
		}

		while (!pending.empty() && pending.front().handOffMicros < tickEnd)
		{
			int64_t arrival= 0;

			CHECK(times.take(pending.front().rtpTimestamp, arrival));
			controller.addFrame(pending.front().sendMicros, arrival, 2000);
			pending.pop_front();
		}

		now= tickEnd;
		controller.tick(now, packets, 0);
	}

	return controller.backoffs();
}

void testTimingFromPackets()
{
	const auto noDrain= [](int64_t) -> int64_t { return 300; };

	// From second 4 each frame's packets take longer to drain than the last
	// frame's did, as they do when a bottleneck's queue is filling.
	const auto growingDrain= [](int64_t sendTime) -> int64_t
	{ return sendTime < 4000000 ? 300 : 300 + (sendTime - 4000000) / k_frameMicros * 2000; };

	// Frames held 80 ms behind a missing packet, their last packets on
	// time: not a queue.
	CHECK(backoffsWithPackets(noDrain, true) == 0);
	CHECK(backoffsWithPackets(noDrain, false) == 0);

	// A frame's own drain time is read, with or without loss beside it.
	CHECK(backoffsWithPackets(growingDrain, false) >= 1);
	CHECK(backoffsWithPackets(growingDrain, true) >= 1);
}

void testSenderRate()
{
	const int64_t second= SenderRate::k_silenceMicros;
	SenderRate rate(4000, 300, 8000);

	CHECK(rate.targetKbps() == 4000);

	// Nothing is cut before the link has connected.
	CHECK(!rate.onTimer(10 * second));
	rate.start(10 * second);

	CHECK(rate.onRequest(6000, 10 * second + 100000));
	CHECK(rate.targetKbps() == 6000);
	CHECK(!rate.onRequest(6000, 10 * second + 200000));
	// A request is held between the floor and the ceiling.
	CHECK(rate.onRequest(20000, 10 * second + 300000) && rate.targetKbps() == 8000);
	CHECK(rate.onRequest(10, 10 * second + 400000) && rate.targetKbps() == 300);
	CHECK(rate.isAtFloor());
	CHECK(rate.onRequest(4000, 10 * second + 500000) && !rate.isAtFloor());

	// A second with no request halves the rate, and again each second.
	const int64_t lastWord= 10 * second + 500000;

	CHECK(!rate.onTimer(lastWord + second - 1));
	CHECK(rate.onTimer(lastWord + second) && rate.targetKbps() == 2000);
	CHECK(!rate.onTimer(lastWord + second + 500000));
	CHECK(rate.onTimer(lastWord + 2 * second) && rate.targetKbps() == 1000);
	CHECK(rate.onTimer(lastWord + 3 * second) && rate.targetKbps() == 500);
	CHECK(rate.onTimer(lastWord + 4 * second) && rate.targetKbps() == 300);
	// At the floor there is nothing left to cut.
	CHECK(!rate.onTimer(lastWord + 5 * second));
	CHECK(rate.silenceCuts() == 4);

	// A request brings it straight back.
	CHECK(rate.onRequest(4000, lastWord + 5 * second + 1) && rate.targetKbps() == 4000);
	CHECK(!rate.onTimer(lastWord + 5 * second + 500000));
}
} // namespace

int main()
{
	testGrowsOnCleanStream();
	testBacksOffOnRisingTransit();
	testHoldBehindMissingPacketIsNotAQueue();
	testHalvesWhenStarved();
	testArrivalTimes();
	testTimingFromPackets();
	testSenderRate();
	return finishTests("test_rate_controller");
}
