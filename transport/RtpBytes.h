#pragma once

#include <rtc/rtc.hpp>

#include <cstdint>

// Reads of the fixed RTP header, for code that sees raw packets.

namespace mikantap
{
// Media handlers receive RTP and RTCP in the same list. RTCP packet types
// occupy 192 to 223 in the second byte, which no RTP payload type with its
// marker bit can produce here.
inline bool isRtpPacket(const rtc::Message& message)
{
	if (message.type != rtc::Message::Binary || message.size() < 12)
	{
		return false;
	}

	const uint8_t second= uint8_t(message[1]);
	return second < 192 || second > 223;
}

// Where the payload starts: past the fixed header, the contributing sources
// and the header extension. Past the end of a packet too short to hold them.
inline size_t rtpHeaderSize(const rtc::Message& packet)
{
	size_t size= 12 + 4 * size_t(uint8_t(packet[0]) & 0x0F);

	if ((uint8_t(packet[0]) & 0x10) != 0)
	{
		if (packet.size() < size + 4)
		{
			return packet.size() + 1;
		}

		const size_t words= (size_t(uint8_t(packet[size + 2])) << 8) | uint8_t(packet[size + 3]);
		size+= 4 + 4 * words;
	}

	return size;
}

inline uint16_t rtpSequence(const rtc::Message& packet)
{
	return uint16_t((uint16_t(uint8_t(packet[2])) << 8) | uint8_t(packet[3]));
}

inline uint32_t rtpTimestamp(const rtc::Message& packet)
{
	return (uint32_t(uint8_t(packet[4])) << 24) | (uint32_t(uint8_t(packet[5])) << 16)
		   | (uint32_t(uint8_t(packet[6])) << 8) | uint32_t(uint8_t(packet[7]));
}

inline uint32_t rtpSsrc(const rtc::Message& packet)
{
	return (uint32_t(uint8_t(packet[8])) << 24) | (uint32_t(uint8_t(packet[9])) << 16)
		   | (uint32_t(uint8_t(packet[10])) << 8) | uint32_t(uint8_t(packet[11]));
}
} // namespace mikantap
