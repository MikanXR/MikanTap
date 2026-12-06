#include "SyntheticVideo.h"

#include "H264Bitstream.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace
{
constexpr size_t k_startCodeSize= 4;
constexpr size_t k_nalHeaderSize= 1;
constexpr size_t k_checkSize= 16;
constexpr size_t k_overheadSize= k_startCodeSize + k_nalHeaderSize + k_checkSize;

// nal_ref_idc 3 with nal_unit_type 5 (IDR slice) and 1 (non-IDR slice).
constexpr uint8_t k_nalHeaderKeyframe= 0x65;
constexpr uint8_t k_nalHeaderNormal= 0x61;

const std::array<uint32_t, 256>& crcTable()
{
	static const std::array<uint32_t, 256> table= []
	{
		std::array<uint32_t, 256> values{};

		for (uint32_t index= 0; index < 256; index++)
		{
			uint32_t value= index;

			for (int bit= 0; bit < 8; bit++)
			{
				value= (value & 1) ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
			}

			values[index]= value;
		}

		return values;
	}();

	return table;
}

uint32_t crc32(const uint8_t* data, size_t size)
{
	const auto& table= crcTable();
	uint32_t crc= 0xFFFFFFFFu;

	for (size_t index= 0; index < size; index++)
	{
		crc= table[(crc ^ data[index]) & 0xFF] ^ (crc >> 8);
	}

	return crc ^ 0xFFFFFFFFu;
}
} // namespace

SyntheticFrameSizes computeFrameSizes(int bitrateKbps, int fps, int keyframeInterval, double keyframeRatio)
{
	const double bytesPerSecond= double(bitrateKbps) * 1000.0 / 8.0;
	double normalBytes= bytesPerSecond / double(fps);

	if (keyframeInterval > 0)
	{
		const double groupBytes= bytesPerSecond * double(keyframeInterval) / double(fps);
		normalBytes= groupBytes / (double(keyframeInterval - 1) + keyframeRatio);
	}

	SyntheticFrameSizes sizes;
	sizes.normalBytes= std::max(size_t(normalBytes), k_overheadSize + 1);
	sizes.keyframeBytes= std::max(size_t(normalBytes * keyframeRatio), k_overheadSize + 1);
	return sizes;
}

std::vector<uint8_t> buildSyntheticFrame(uint32_t frameIndex, bool isKeyframe, size_t totalBytes)
{
	totalBytes= std::max(totalBytes, k_overheadSize + 1);

	std::vector<uint8_t> frame(totalBytes);
	const size_t fillerBytes= totalBytes - k_overheadSize;

	frame[0]= 0;
	frame[1]= 0;
	frame[2]= 0;
	frame[3]= 1;
	frame[4]= isKeyframe ? k_nalHeaderKeyframe : k_nalHeaderNormal;

	// A cheap generator seeded by the frame index, so no two frames share filler.
	uint8_t* filler= frame.data() + k_overheadSize;
	uint32_t state= frameIndex * 2654435761u + 1u;

	for (size_t index= 0; index < fillerBytes; index++)
	{
		state^= state << 13;
		state^= state >> 17;
		state^= state << 5;
		filler[index]= uint8_t(state % 255 + 1);
	}

	char check[k_checkSize + 1];
	std::snprintf(check, sizeof(check), "%08X%08X", unsigned(fillerBytes), unsigned(crc32(filler, fillerBytes)));
	std::copy(check, check + k_checkSize, frame.begin() + k_startCodeSize + k_nalHeaderSize);

	return frame;
}

bool isSyntheticFrameComplete(const uint8_t* accessUnit, size_t size)
{
	for (const NalUnit& unit : splitAnnexB(accessUnit, size))
	{
		if (unit.type() != k_nalSlice && unit.type() != k_nalIdrSlice)
		{
			continue;
		}

		if (unit.size < k_nalHeaderSize + k_checkSize)
		{
			return false;
		}

		const char* check= reinterpret_cast<const char*>(unit.data) + k_nalHeaderSize;
		const uint8_t* filler= unit.data + k_nalHeaderSize + k_checkSize;
		const size_t fillerBytes= unit.size - k_nalHeaderSize - k_checkSize;

		const unsigned long statedBytes= std::strtoul(std::string(check, 8).c_str(), nullptr, 16);
		const unsigned long statedCrc= std::strtoul(std::string(check + 8, 8).c_str(), nullptr, 16);

		return statedBytes == fillerBytes && statedCrc == crc32(filler, fillerBytes);
	}

	return false;
}
