#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

// Reads and small edits of an H.264 Annex B access unit: the encoded bytes of
// one frame, as NAL units each led by a 00 00 01 or 00 00 00 01 start code.

constexpr uint8_t k_nalSlice= 1;
constexpr uint8_t k_nalIdrSlice= 5;
constexpr uint8_t k_nalSei= 6;
constexpr uint8_t k_nalSps= 7;
constexpr uint8_t k_nalPps= 8;

struct NalUnit
{
	// The NAL unit without its start code. The first byte is the NAL header.
	const uint8_t* data= nullptr;
	size_t size= 0;
	// Where its start code begins in the access unit.
	size_t startCodeOffset= 0;

	uint8_t type() const { return size > 0 ? uint8_t(data[0] & 0x1F) : 0; }
};

inline std::vector<NalUnit> splitAnnexB(const uint8_t* bytes, size_t size)
{
	std::vector<NalUnit> units;
	size_t offset= 0;

	const auto findStartCode= [bytes, size](size_t from, size_t& codeLength) -> size_t
	{
		for (size_t index= from; index + 3 <= size; index++)
		{
			if (bytes[index] == 0 && bytes[index + 1] == 0)
			{
				if (bytes[index + 2] == 1)
				{
					codeLength= 3;
					return index;
				}

				if (index + 4 <= size && bytes[index + 2] == 0 && bytes[index + 3] == 1)
				{
					codeLength= 4;
					return index;
				}
			}
		}

		return size;
	};

	size_t codeLength= 0;
	size_t start= findStartCode(offset, codeLength);

	while (start < size)
	{
		const size_t payload= start + codeLength;
		size_t nextLength= 0;
		const size_t next= findStartCode(payload, nextLength);

		NalUnit unit;
		unit.data= bytes + payload;
		unit.size= next - payload;
		unit.startCodeOffset= start;

		if (unit.size > 0)
		{
			units.push_back(unit);
		}

		start= next;
		codeLength= nextLength;
	}

	return units;
}

struct AccessUnitInfo
{
	bool hasIdr= false;
	bool hasSps= false;
	bool hasPps= false;
	int sliceCount= 0;
};

inline AccessUnitInfo inspectAccessUnit(const uint8_t* bytes, size_t size)
{
	AccessUnitInfo info;

	for (const NalUnit& unit : splitAnnexB(bytes, size))
	{
		switch (unit.type())
		{
		case k_nalIdrSlice:
			info.hasIdr= true;
			info.sliceCount++;
			break;
		case k_nalSlice:
			info.sliceCount++;
			break;
		case k_nalSps:
			info.hasSps= true;
			break;
		case k_nalPps:
			info.hasPps= true;
			break;
		default:
			break;
		}
	}

	return info;
}

inline AccessUnitInfo inspectAccessUnit(const std::vector<uint8_t>& accessUnit)
{
	return inspectAccessUnit(accessUnit.data(), accessUnit.size());
}

// The frame tag: this frame's index and the sender's clock when it was encoded,
// carried in a "user data unregistered" SEI message that decoders skip. The 16
// bytes below identify the message as ours.
namespace frame_tag
{
constexpr uint8_t k_uuid[16]= {0x4D, 0x69, 0x6B, 0x61, 0x6E, 0x54, 0x61, 0x70,
							   0x46, 0x72, 0x61, 0x6D, 0x65, 0x54, 0x61, 0x67};
constexpr uint8_t k_seiUserDataUnregistered= 5;
constexpr size_t k_payloadSize= sizeof(k_uuid) + sizeof(uint32_t) + sizeof(int64_t);
} // namespace frame_tag

// Builds the tag as a complete NAL unit with its start code. Inside a NAL unit
// two zero bytes may not be followed by a byte of 3 or less, so a 3 is inserted
// wherever the raw bytes would do that.
inline std::vector<uint8_t> buildFrameTag(uint32_t frameIndex, int64_t sendMicros)
{
	std::vector<uint8_t> raw;
	raw.push_back(frame_tag::k_seiUserDataUnregistered);
	raw.push_back(uint8_t(frame_tag::k_payloadSize));
	raw.insert(raw.end(), std::begin(frame_tag::k_uuid), std::end(frame_tag::k_uuid));

	for (int shift= 0; shift < 32; shift+= 8)
	{
		raw.push_back(uint8_t(frameIndex >> shift));
	}

	for (int shift= 0; shift < 64; shift+= 8)
	{
		raw.push_back(uint8_t(uint64_t(sendMicros) >> shift));
	}

	// The stop bit that ends the message.
	raw.push_back(0x80);

	std::vector<uint8_t> nal= {0, 0, 0, 1, k_nalSei};
	int zeros= 0;

	for (uint8_t byte : raw)
	{
		if (zeros >= 2 && byte <= 3)
		{
			nal.push_back(3);
			zeros= 0;
		}

		nal.push_back(byte);
		zeros= byte == 0 ? zeros + 1 : 0;
	}

	return nal;
}

// Puts the tag in front of the frame's first slice, after any parameter sets.
inline void spliceFrameTag(std::vector<uint8_t>& accessUnit, uint32_t frameIndex, int64_t sendMicros)
{
	size_t insertAt= accessUnit.size();

	for (const NalUnit& unit : splitAnnexB(accessUnit.data(), accessUnit.size()))
	{
		if (unit.type() == k_nalSlice || unit.type() == k_nalIdrSlice)
		{
			insertAt= unit.startCodeOffset;
			break;
		}
	}

	const std::vector<uint8_t> tag= buildFrameTag(frameIndex, sendMicros);
	accessUnit.insert(accessUnit.begin() + ptrdiff_t(insertAt), tag.begin(), tag.end());
}

inline bool readFrameTag(const uint8_t* bytes, size_t size, uint32_t& frameIndex, int64_t& sendMicros)
{
	for (const NalUnit& unit : splitAnnexB(bytes, size))
	{
		if (unit.type() != k_nalSei)
		{
			continue;
		}

		// Undo the inserted 3s.
		std::vector<uint8_t> raw;
		int zeros= 0;

		for (size_t index= 1; index < unit.size; index++)
		{
			const uint8_t byte= unit.data[index];

			if (zeros >= 2 && byte == 3)
			{
				zeros= 0;
				continue;
			}

			raw.push_back(byte);
			zeros= byte == 0 ? zeros + 1 : 0;
		}

		if (raw.size() < 2 + frame_tag::k_payloadSize || raw[0] != frame_tag::k_seiUserDataUnregistered
			|| raw[1] != frame_tag::k_payloadSize || std::memcmp(raw.data() + 2, frame_tag::k_uuid, 16) != 0)
		{
			continue;
		}

		const uint8_t* fields= raw.data() + 2 + 16;
		frameIndex= 0;

		for (int index= 0; index < 4; index++)
		{
			frameIndex|= uint32_t(fields[index]) << (8 * index);
		}

		uint64_t micros= 0;

		for (int index= 0; index < 8; index++)
		{
			micros|= uint64_t(fields[4 + index]) << (8 * index);
		}

		sendMicros= int64_t(micros);
		return true;
	}

	return false;
}
