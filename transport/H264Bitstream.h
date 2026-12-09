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

// A "user data unregistered" SEI message, which decoders skip, as a complete NAL
// unit with its start code: 16 bytes that say whose message it is, then its
// fields. Inside a NAL unit two zero bytes may not be followed by a byte of 3
// or less, so a 3 is inserted wherever the raw bytes would do that.
constexpr uint8_t k_seiUserDataUnregistered= 5;
constexpr size_t k_seiUuidSize= 16;

inline std::vector<uint8_t> buildUserDataSei(const uint8_t* uuid, const uint8_t* fields, size_t fieldsSize)
{
	std::vector<uint8_t> raw;
	raw.push_back(k_seiUserDataUnregistered);
	raw.push_back(uint8_t(k_seiUuidSize + fieldsSize));
	raw.insert(raw.end(), uuid, uuid + k_seiUuidSize);
	raw.insert(raw.end(), fields, fields + fieldsSize);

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

// Copies out the fields of the first message in the access unit that carries
// this uuid and this many bytes of fields. Messages of any other kind are
// passed over.
inline bool readUserDataSei(const uint8_t* bytes, size_t size, const uint8_t* uuid, uint8_t* outFields,
							size_t fieldsSize)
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

		const size_t payloadSize= k_seiUuidSize + fieldsSize;

		if (raw.size() < 2 + payloadSize || raw[0] != k_seiUserDataUnregistered || raw[1] != payloadSize
			|| std::memcmp(raw.data() + 2, uuid, k_seiUuidSize) != 0)
		{
			continue;
		}

		std::memcpy(outFields, raw.data() + 2 + k_seiUuidSize, fieldsSize);
		return true;
	}

	return false;
}

// Puts a NAL unit in front of the frame's first slice, after any parameter
// sets and whatever was put there before it.
inline void spliceBeforeSlice(std::vector<uint8_t>& accessUnit, const std::vector<uint8_t>& nal)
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

	accessUnit.insert(accessUnit.begin() + ptrdiff_t(insertAt), nal.begin(), nal.end());
}

// The frame tag: this frame's index and the sender's clock when it was encoded.
// The 16 bytes below identify the message as ours.
namespace frame_tag
{
constexpr uint8_t k_uuid[k_seiUuidSize]= {0x4D, 0x69, 0x6B, 0x61, 0x6E, 0x54, 0x61, 0x70,
										  0x46, 0x72, 0x61, 0x6D, 0x65, 0x54, 0x61, 0x67};
constexpr size_t k_fieldsSize= sizeof(uint32_t) + sizeof(int64_t);
} // namespace frame_tag

inline std::vector<uint8_t> buildFrameTag(uint32_t frameIndex, int64_t sendMicros)
{
	uint8_t fields[frame_tag::k_fieldsSize];

	for (int index= 0; index < 4; index++)
	{
		fields[index]= uint8_t(frameIndex >> (8 * index));
	}

	for (int index= 0; index < 8; index++)
	{
		fields[4 + index]= uint8_t(uint64_t(sendMicros) >> (8 * index));
	}

	return buildUserDataSei(frame_tag::k_uuid, fields, sizeof(fields));
}

inline void spliceFrameTag(std::vector<uint8_t>& accessUnit, uint32_t frameIndex, int64_t sendMicros)
{
	spliceBeforeSlice(accessUnit, buildFrameTag(frameIndex, sendMicros));
}

inline bool readFrameTag(const uint8_t* bytes, size_t size, uint32_t& frameIndex, int64_t& sendMicros)
{
	uint8_t fields[frame_tag::k_fieldsSize];

	if (!readUserDataSei(bytes, size, frame_tag::k_uuid, fields, sizeof(fields)))
	{
		return false;
	}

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

// The published index: the index the picture's maker published it under, which
// is the video frame a Mikan client rendered it for, or -1 from a client that
// runs free. A message of its own beside the frame tag, whose index stays the
// sender's own count. A stream without it comes from a sender that does not
// tell, and a reader that does not know it passes it over.
namespace published_index
{
constexpr uint8_t k_uuid[k_seiUuidSize]= {0x4D, 0x69, 0x6B, 0x61, 0x6E, 0x54, 0x61, 0x70,
										  0x50, 0x75, 0x62, 0x49, 0x6E, 0x64, 0x65, 0x78};
constexpr size_t k_fieldsSize= sizeof(int64_t);
} // namespace published_index

inline std::vector<uint8_t> buildPublishedIndex(int64_t publishedIndex)
{
	uint8_t fields[published_index::k_fieldsSize];

	for (int index= 0; index < 8; index++)
	{
		fields[index]= uint8_t(uint64_t(publishedIndex) >> (8 * index));
	}

	return buildUserDataSei(published_index::k_uuid, fields, sizeof(fields));
}

inline void splicePublishedIndex(std::vector<uint8_t>& accessUnit, int64_t publishedIndex)
{
	spliceBeforeSlice(accessUnit, buildPublishedIndex(publishedIndex));
}

inline bool readPublishedIndex(const uint8_t* bytes, size_t size, int64_t& publishedIndex)
{
	uint8_t fields[published_index::k_fieldsSize];

	if (!readUserDataSei(bytes, size, published_index::k_uuid, fields, sizeof(fields)))
	{
		return false;
	}

	uint64_t value= 0;

	for (int index= 0; index < 8; index++)
	{
		value|= uint64_t(fields[index]) << (8 * index);
	}

	publishedIndex= int64_t(value);
	return true;
}
