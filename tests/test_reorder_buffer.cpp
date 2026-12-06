#include "Check.h"
#include "ReorderBuffer.h"

#include <cstdint>
#include <vector>

using mikantap::ReorderBuffer;

namespace
{
constexpr int k_holdMs= 100;
constexpr int k_nackDelayMs= 5;
constexpr int k_nackRepeatMs= 30;
constexpr uint32_t k_ssrc= 42;

// Every test starts its clock here, well clear of zero.
constexpr int64_t k_start= 1000000;

constexpr int64_t ms(int64_t count) { return count * 1000; }

rtc::message_ptr makePacket(uint16_t sequence)
{
	auto packet= rtc::make_message(size_t(16), rtc::Message::Binary);
	auto* bytes= reinterpret_cast<uint8_t*>(packet->data());

	std::fill(bytes, bytes + 16, uint8_t(0));
	bytes[0]= 0x80;
	bytes[1]= 96;
	bytes[2]= uint8_t(sequence >> 8);
	bytes[3]= uint8_t(sequence);
	bytes[8]= uint8_t(k_ssrc >> 24);
	bytes[9]= uint8_t(k_ssrc >> 16);
	bytes[10]= uint8_t(k_ssrc >> 8);
	bytes[11]= uint8_t(k_ssrc);
	return packet;
}

// Releases what is ready and returns its sequence numbers.
std::vector<uint16_t> release(ReorderBuffer& buffer, int64_t now)
{
	rtc::message_vector released;
	std::vector<uint16_t> sequences;

	buffer.release(released, now);

	for (const auto& packet : released)
	{
		sequences.push_back(mikantap::rtpSequence(*packet));
	}

	return sequences;
}

using Sequences= std::vector<uint16_t>;

void testInOrder()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	for (uint16_t sequence= 10; sequence < 13; sequence++)
	{
		buffer.insert(makePacket(sequence), k_start);
		CHECK(release(buffer, k_start) == Sequences{sequence});
	}

	CHECK(!buffer.hasPending());
	CHECK(buffer.lostPackets() == 0);
	CHECK(buffer.takeRequest(k_start + ms(50)) == nullptr);
}

void testOutOfOrder()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	buffer.insert(makePacket(10), k_start);
	CHECK(release(buffer, k_start) == Sequences{10});

	buffer.insert(makePacket(12), k_start + ms(1));
	CHECK(release(buffer, k_start + ms(1)).empty());
	CHECK(buffer.hasPending());

	// It turns up before anyone had to ask.
	buffer.insert(makePacket(11), k_start + ms(2));
	CHECK((release(buffer, k_start + ms(2)) == Sequences{11, 12}));
	CHECK(!buffer.hasPending());
	CHECK(buffer.lostPackets() == 0);
	CHECK(buffer.givenUpPackets() == 0);
}

void testGapFilledByLatePacket()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	buffer.insert(makePacket(10), k_start);
	buffer.insert(makePacket(12), k_start);
	CHECK(release(buffer, k_start) == Sequences{10});

	// Not asked for until it has been missing the delay
	CHECK(buffer.takeRequest(k_start + ms(4)) == nullptr);

	const rtc::message_ptr request= buffer.takeRequest(k_start + ms(5));

	CHECK(request != nullptr);

	if (request)
	{
		const auto* bytes= reinterpret_cast<const uint8_t*>(request->data());

		CHECK(request->type == rtc::Message::Control);
		CHECK(request->size() == 16);
		// A generic NACK naming packet 11 of the stream and nothing after it
		CHECK(bytes[0] == 0x81 && bytes[1] == 205);
		CHECK(bytes[11] == k_ssrc);
		CHECK(bytes[12] == 0 && bytes[13] == 11);
		CHECK(bytes[14] == 0 && bytes[15] == 0);
	}

	// Asked again only after the repeat time
	CHECK(buffer.takeRequest(k_start + ms(20)) == nullptr);
	CHECK(buffer.takeRequest(k_start + ms(35)) != nullptr);
	CHECK(buffer.requestsSent() == 2);

	// The retransmission lands between frames, with no other packet arriving,
	// and both packets come out at once.
	CHECK(release(buffer, k_start + ms(39)).empty());
	buffer.insert(makePacket(11), k_start + ms(40));
	CHECK((release(buffer, k_start + ms(40)) == Sequences{11, 12}));

	CHECK(buffer.lostPackets() == 1);
	CHECK(buffer.givenUpPackets() == 0);
	CHECK(!buffer.hasPending());
}

void testGapGivenUpOnTimer()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	buffer.insert(makePacket(10), k_start);
	buffer.insert(makePacket(12), k_start);
	CHECK(release(buffer, k_start) == Sequences{10});

	// Nothing more arrives. Time alone moves the stream on.
	CHECK(release(buffer, k_start + ms(50)).empty());
	CHECK(release(buffer, k_start + ms(99)).empty());
	CHECK(buffer.givenUpPackets() == 0);

	CHECK(release(buffer, k_start + ms(100)) == Sequences{12});
	CHECK(buffer.givenUpPackets() == 1);
	CHECK(buffer.lostPackets() == 1);
	CHECK(!buffer.hasPending());

	// The packet given up is refused if it turns up after all.
	buffer.insert(makePacket(11), k_start + ms(120));
	CHECK(release(buffer, k_start + ms(120)).empty());
	CHECK(!buffer.hasPending());
}

void testSequenceWrap()
{
	{
		ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);
		const Sequences order= {65534, 65535, 0, 1};

		for (uint16_t sequence : order)
		{
			buffer.insert(makePacket(sequence), k_start);
			CHECK(release(buffer, k_start) == Sequences{sequence});
		}

		CHECK(buffer.lostPackets() == 0);
	}

	{
		// Out of order across the wrap
		ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

		buffer.insert(makePacket(65535), k_start);
		CHECK(release(buffer, k_start) == Sequences{65535});

		buffer.insert(makePacket(1), k_start);
		CHECK(release(buffer, k_start).empty());

		buffer.insert(makePacket(0), k_start + ms(1));
		CHECK((release(buffer, k_start + ms(1)) == Sequences{0, 1}));
		CHECK(buffer.givenUpPackets() == 0);
	}

	{
		// A gap across the wrap is asked for under its 16-bit number.
		ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

		buffer.insert(makePacket(65535), k_start);
		buffer.insert(makePacket(1), k_start);
		CHECK(release(buffer, k_start) == Sequences{65535});

		const rtc::message_ptr request= buffer.takeRequest(k_start + ms(5));

		CHECK(request != nullptr);

		if (request)
		{
			const auto* bytes= reinterpret_cast<const uint8_t*>(request->data());
			CHECK(bytes[12] == 0 && bytes[13] == 0);
		}
	}
}

void testRequestNamesSeveralPackets()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	// 11, 12 and 14 are missing.
	buffer.insert(makePacket(10), k_start);
	buffer.insert(makePacket(13), k_start);
	buffer.insert(makePacket(15), k_start);

	const rtc::message_ptr request= buffer.takeRequest(k_start + ms(5));

	CHECK(request != nullptr);

	if (request)
	{
		const auto* bytes= reinterpret_cast<const uint8_t*>(request->data());

		// One entry: packet 11, with the packets 1 and 3 after it flagged
		CHECK(request->size() == 16);
		CHECK(bytes[13] == 11);
		CHECK(bytes[14] == 0 && bytes[15] == 0x05);
	}
}

void testRequestsTurnedOff()
{
	{
		ReorderBuffer buffer(k_holdMs, -1, k_nackRepeatMs);

		buffer.insert(makePacket(10), k_start);
		buffer.insert(makePacket(12), k_start);
		CHECK(buffer.takeRequest(k_start + ms(50)) == nullptr);

		// It still gives up on time.
		CHECK((release(buffer, k_start + ms(100)) == Sequences{10, 12}));
		CHECK(buffer.givenUpPackets() == 1);
	}

	{
		ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

		buffer.insert(makePacket(10), k_start);
		buffer.insert(makePacket(12), k_start);

		buffer.setRequestsEnabled(false);
		CHECK(buffer.takeRequest(k_start + ms(10)) == nullptr);

		buffer.setRequestsEnabled(true);
		CHECK(buffer.takeRequest(k_start + ms(11)) != nullptr);
	}
}

void testDuplicate()
{
	ReorderBuffer buffer(k_holdMs, k_nackDelayMs, k_nackRepeatMs);

	buffer.insert(makePacket(10), k_start);
	buffer.insert(makePacket(12), k_start);
	buffer.insert(makePacket(12), k_start);
	buffer.insert(makePacket(10), k_start);
	CHECK(release(buffer, k_start) == Sequences{10});

	buffer.insert(makePacket(11), k_start);
	CHECK((release(buffer, k_start) == Sequences{11, 12}));
	CHECK(!buffer.hasPending());
}
} // namespace

int main()
{
	testInOrder();
	testOutOfOrder();
	testGapFilledByLatePacket();
	testGapGivenUpOnTimer();
	testSequenceWrap();
	testRequestNamesSeveralPackets();
	testRequestsTurnedOff();
	testDuplicate();
	return finishTests("test_reorder_buffer");
}
