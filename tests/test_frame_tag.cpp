#include "Check.h"
#include "H264Bitstream.h"

#include <cstdint>
#include <vector>

namespace
{
const std::vector<uint8_t> k_sps= {0, 0, 0, 1, 0x67, 0x42, 0xC0, 0x1F, 0x8C};
const std::vector<uint8_t> k_pps= {0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80};
const std::vector<uint8_t> k_idrSlice= {0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0x43, 0x55};
const std::vector<uint8_t> k_slice= {0, 0, 0, 1, 0x61, 0x9A, 0x12, 0x34, 0x56, 0x78};

std::vector<uint8_t> join(std::initializer_list<std::vector<uint8_t>> parts)
{
	std::vector<uint8_t> joined;

	for (const auto& part : parts)
	{
		joined.insert(joined.end(), part.begin(), part.end());
	}

	return joined;
}

// Two zero bytes followed by a byte of 3 or less would read as a start code
// or be taken for an escape, so none may appear inside a NAL unit.
bool hasForbiddenRun(const NalUnit& unit)
{
	for (size_t index= 0; index + 2 < unit.size; index++)
	{
		if (unit.data[index] == 0 && unit.data[index + 1] == 0 && unit.data[index + 2] < 3)
		{
			return true;
		}
	}

	return false;
}

void checkRoundTrip(uint32_t frameIndex, int64_t sendMicros)
{
	const std::vector<uint8_t> tag= buildFrameTag(frameIndex, sendMicros);
	const std::vector<NalUnit> units= splitAnnexB(tag.data(), tag.size());

	// However many zero bytes the two values hold, the tag stays one unit.
	CHECK(units.size() == 1);
	CHECK(!units.empty() && units[0].type() == k_nalSei);
	CHECK(!units.empty() && !hasForbiddenRun(units[0]));

	uint32_t readIndex= ~frameIndex;
	int64_t readMicros= ~sendMicros;

	CHECK(readFrameTag(tag.data(), tag.size(), readIndex, readMicros));
	CHECK(readIndex == frameIndex);
	CHECK(readMicros == sendMicros);
}

void testBuildAndRead()
{
	checkRoundTrip(1, 1234567);
	checkRoundTrip(0xFFFFFFFFu, 0x7FFFFFFFFFFFFFFFll);

	// Runs of zero bytes, each of which needs an escape
	checkRoundTrip(0, 0);
	checkRoundTrip(0x00000100u, 0x0000000300000001ll);
	checkRoundTrip(0x01000000u, 0x0100000000000000ll);
	checkRoundTrip(0x00030000u, 0x0000020000030000ll);
}

void testSpliceIntoKeyframe()
{
	std::vector<uint8_t> accessUnit= join({k_sps, k_pps, k_idrSlice});
	const size_t sizeBefore= accessUnit.size();

	spliceFrameTag(accessUnit, 0, 0);

	const std::vector<NalUnit> units= splitAnnexB(accessUnit.data(), accessUnit.size());

	// The tag sits after the parameter sets and in front of the slice.
	CHECK(units.size() == 4);

	if (units.size() == 4)
	{
		CHECK(units[0].type() == k_nalSps);
		CHECK(units[1].type() == k_nalPps);
		CHECK(units[2].type() == k_nalSei);
		CHECK(units[3].type() == k_nalIdrSlice);
		// The slice is untouched.
		CHECK(units[3].size == k_idrSlice.size() - 3);
		CHECK(std::memcmp(units[3].data, k_idrSlice.data() + 3, units[3].size) == 0);
	}

	CHECK(accessUnit.size() > sizeBefore);

	uint32_t frameIndex= 99;
	int64_t sendMicros= 99;

	CHECK(readFrameTag(accessUnit.data(), accessUnit.size(), frameIndex, sendMicros));
	CHECK(frameIndex == 0);
	CHECK(sendMicros == 0);

	const AccessUnitInfo info= inspectAccessUnit(accessUnit);
	CHECK(info.hasIdr && info.hasSps && info.hasPps && info.sliceCount == 1);
}

void testSpliceIntoPlainFrame()
{
	std::vector<uint8_t> accessUnit= k_slice;

	spliceFrameTag(accessUnit, 4242, 9000000000ll);

	const std::vector<NalUnit> units= splitAnnexB(accessUnit.data(), accessUnit.size());

	CHECK(units.size() == 2);
	CHECK(units.size() == 2 && units[0].type() == k_nalSei && units[1].type() == k_nalSlice);

	uint32_t frameIndex= 0;
	int64_t sendMicros= 0;

	CHECK(readFrameTag(accessUnit.data(), accessUnit.size(), frameIndex, sendMicros));
	CHECK(frameIndex == 4242);
	CHECK(sendMicros == 9000000000ll);
	CHECK(!inspectAccessUnit(accessUnit).hasIdr);
}

void testNoTag()
{
	const std::vector<uint8_t> accessUnit= join({k_sps, k_pps, k_idrSlice});
	uint32_t frameIndex= 0;
	int64_t sendMicros= 0;

	CHECK(!readFrameTag(accessUnit.data(), accessUnit.size(), frameIndex, sendMicros));

	// Another SEI message is not mistaken for the tag.
	const std::vector<uint8_t> otherSei= {0, 0, 0, 1, k_nalSei, 5, 4, 1, 2, 3, 4, 0x80};
	CHECK(!readFrameTag(otherSei.data(), otherSei.size(), frameIndex, sendMicros));
}
void checkPublishedIndexRoundTrip(int64_t publishedIndex)
{
	const std::vector<uint8_t> unit= buildPublishedIndex(publishedIndex);
	const std::vector<NalUnit> units= splitAnnexB(unit.data(), unit.size());

	CHECK(units.size() == 1);
	CHECK(!units.empty() && units[0].type() == k_nalSei);
	CHECK(!units.empty() && !hasForbiddenRun(units[0]));

	int64_t readIndex= ~publishedIndex;

	CHECK(readPublishedIndex(unit.data(), unit.size(), readIndex));
	CHECK(readIndex == publishedIndex);
}

void testPublishedIndex()
{
	checkPublishedIndexRoundTrip(-1);
	checkPublishedIndexRoundTrip(0);
	checkPublishedIndexRoundTrip(1);
	checkPublishedIndexRoundTrip(0x0000000300000001ll);
	checkPublishedIndexRoundTrip(0x0100000000000000ll);
	checkPublishedIndexRoundTrip(0x7FFFFFFFFFFFFFFFll);

	// Beside the frame tag, each is read as itself and neither as the other.
	std::vector<uint8_t> accessUnit= join({k_sps, k_pps, k_idrSlice});

	spliceFrameTag(accessUnit, 7, 123456);
	splicePublishedIndex(accessUnit, 9001);

	const std::vector<NalUnit> units= splitAnnexB(accessUnit.data(), accessUnit.size());

	// The tag comes first, where a reader that knows only the tag looks.
	CHECK(units.size() == 5);

	if (units.size() == 5)
	{
		CHECK(units[0].type() == k_nalSps);
		CHECK(units[1].type() == k_nalPps);
		CHECK(units[2].type() == k_nalSei);
		CHECK(units[3].type() == k_nalSei);
		CHECK(units[4].type() == k_nalIdrSlice);
		CHECK(units[4].size == k_idrSlice.size() - 3);

		uint32_t tagIndex= 0;
		int64_t sendMicros= 0;

		// The first of the two units alone is the tag.
		CHECK(readFrameTag(units[2].data - 4, units[2].size + 4, tagIndex, sendMicros));
	}

	uint32_t frameIndex= 0;
	int64_t sendMicros= 0;
	int64_t publishedIndex= 0;

	CHECK(readFrameTag(accessUnit.data(), accessUnit.size(), frameIndex, sendMicros));
	CHECK(frameIndex == 7 && sendMicros == 123456);
	CHECK(readPublishedIndex(accessUnit.data(), accessUnit.size(), publishedIndex));
	CHECK(publishedIndex == 9001);

	// The other order reads the same, which is what a reader that passes
	// over messages it does not know comes to.
	std::vector<uint8_t> otherOrder= k_slice;

	splicePublishedIndex(otherOrder, -1);
	spliceFrameTag(otherOrder, 8, 5);
	CHECK(readFrameTag(otherOrder.data(), otherOrder.size(), frameIndex, sendMicros));
	CHECK(frameIndex == 8 && sendMicros == 5);
	CHECK(readPublishedIndex(otherOrder.data(), otherOrder.size(), publishedIndex));
	CHECK(publishedIndex == -1);

	// A stream with the tag alone has no published index, and what the
	// caller held is left as it was.
	std::vector<uint8_t> tagOnly= k_slice;

	spliceFrameTag(tagOnly, 9, 5);
	publishedIndex= -1;
	CHECK(!readPublishedIndex(tagOnly.data(), tagOnly.size(), publishedIndex));
	CHECK(publishedIndex == -1);
}
} // namespace

int main()
{
	testBuildAndRead();
	testSpliceIntoKeyframe();
	testSpliceIntoPlainFrame();
	testNoTag();
	testPublishedIndex();
	return finishTests("test_frame_tag");
}
