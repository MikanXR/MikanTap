#include "Check.h"
#include "TapControl.h"

#include <cstdint>
#include <string>
#include <vector>

using namespace mikantap;

namespace
{
std::vector<uint8_t> makeBytes(size_t size)
{
	std::vector<uint8_t> bytes(size);

	for (size_t index= 0; index < size; index++)
	{
		bytes[index]= uint8_t((index * 131 + 7) ^ (index >> 8));
	}

	return bytes;
}

void testMessages()
{
	std::printf("control messages\n");

	const std::string message= formatControlMessage("get", {"7", "/geometry/room one.glb"});
	ControlMessage parsed;

	CHECK(isControlMessage(message));
	CHECK(!isControlMessage("{\"jsonrpc\":\"2.0\"}"));
	CHECK(!isControlMessage(""));

	// The link's own messages start with the same byte and another word.
	CHECK(!isControlMessage("\x1E"
							"link ping 1 2 3"));

	// The last word takes the rest of the line, spaces and all.
	CHECK(parseControlMessage(message, 2, parsed));
	CHECK(parsed.verb == "get");
	CHECK(parsed.words == (std::vector<std::string>{"7", "/geometry/room one.glb"}));

	CHECK(parseControlMessage(formatControlMessage("fail", {"7", "no such file"}), 2, parsed));
	CHECK(parsed.verb == "fail");
	CHECK(parsed.words == (std::vector<std::string>{"7", "no such file"}));

	// Fewer words than asked for is what there is.
	CHECK(parseControlMessage(formatControlMessage("get", {"7"}), 2, parsed));
	CHECK(parsed.words == std::vector<std::string>{"7"});

	CHECK(parseControlMessage(formatControlMessage("bye", {}), 2, parsed));
	CHECK(parsed.verb == "bye" && parsed.words.empty());

	CHECK(!parseControlMessage("get 7 /geometry/x", 2, parsed));
	CHECK(!parseControlMessage(formatControlMessage("", {}), 2, parsed));
}

void testBase64()
{
	std::printf("base64\n");

	const auto encode= [](const std::string& text)
	{ return encodeBase64(reinterpret_cast<const uint8_t*>(text.data()), text.size()); };

	CHECK(encode("") == "");
	CHECK(encode("f") == "Zg==");
	CHECK(encode("fo") == "Zm8=");
	CHECK(encode("foo") == "Zm9v");
	CHECK(encode("foobar") == "Zm9vYmFy");

	for (size_t size : {size_t(0), size_t(1), size_t(2), size_t(3), size_t(255), size_t(4099)})
	{
		const std::vector<uint8_t> bytes= makeBytes(size);
		std::vector<uint8_t> decoded;

		CHECK(decodeBase64(encodeBase64(bytes.data(), bytes.size()), decoded));
		CHECK(decoded == bytes);
	}

	std::vector<uint8_t> decoded;

	CHECK(!decodeBase64("Zg=", decoded));
	CHECK(!decodeBase64("Z!==", decoded));
	CHECK(!decodeBase64("Zg==Zm9v", decoded));
}

// Feeds a file's parts through an assembler and returns the last result
FilePartAssembler::Result assemble(FilePartAssembler& assembler, const std::vector<std::string>& parts, std::string& id,
								   std::vector<uint8_t>& data)
{
	FilePartAssembler::Result result= FilePartAssembler::Result::refused;

	for (const std::string& part : parts)
	{
		ControlMessage message;

		CHECK(parseControlMessage(part, 4, message));
		CHECK(message.verb == "part");
		result= assembler.add(message.words, id, data);
	}

	return result;
}

void testFileParts()
{
	std::printf("a file in parts\n");

	FilePartAssembler assembler;
	std::string id;
	std::vector<uint8_t> data;

	// Under one chunk, exactly two chunks, and a little over two
	for (size_t size : {size_t(100), k_controlChunkBytes * 2, k_controlChunkBytes * 2 + 17})
	{
		const std::vector<uint8_t> bytes= makeBytes(size);
		const std::vector<std::string> parts= formatFileParts("12", bytes.data(), bytes.size());

		CHECK(parts.size() == (size + k_controlChunkBytes - 1) / k_controlChunkBytes);
		CHECK(assemble(assembler, parts, id, data) == FilePartAssembler::Result::complete);
		CHECK(id == "12");
		CHECK(data == bytes);
	}

	// An empty file is one part.
	const std::vector<std::string> emptyParts= formatFileParts("3", nullptr, 0);

	CHECK(emptyParts.size() == 1);
	CHECK(assemble(assembler, emptyParts, id, data) == FilePartAssembler::Result::complete);
	CHECK(data.empty());

	// Two files at once, their parts interleaved
	const std::vector<uint8_t> first= makeBytes(k_controlChunkBytes + 5);
	const std::vector<uint8_t> second= makeBytes(k_controlChunkBytes + 900);
	const std::vector<std::string> firstParts= formatFileParts("a", first.data(), first.size());
	const std::vector<std::string> secondParts= formatFileParts("b", second.data(), second.size());

	CHECK(assemble(assembler, {firstParts[0]}, id, data) == FilePartAssembler::Result::partial);
	CHECK(assemble(assembler, {secondParts[0]}, id, data) == FilePartAssembler::Result::partial);
	CHECK(assemble(assembler, {firstParts[1]}, id, data) == FilePartAssembler::Result::complete);
	CHECK(id == "a" && data == first);
	CHECK(assemble(assembler, {secondParts[1]}, id, data) == FilePartAssembler::Result::complete);
	CHECK(id == "b" && data == second);

	// A part out of order is refused, and so is the rest of its file.
	CHECK(assemble(assembler, {firstParts[1]}, id, data) == FilePartAssembler::Result::refused);
	CHECK(assemble(assembler, {firstParts[0]}, id, data) == FilePartAssembler::Result::partial);
	CHECK(assemble(assembler, {firstParts[0]}, id, data) == FilePartAssembler::Result::partial);
	CHECK(assemble(assembler, {firstParts[1]}, id, data) == FilePartAssembler::Result::complete);
	CHECK(data == first);

	// A dropped file starts again from its first part.
	CHECK(assemble(assembler, {firstParts[0]}, id, data) == FilePartAssembler::Result::partial);
	assembler.drop("a");
	CHECK(assemble(assembler, {firstParts[1]}, id, data) == FilePartAssembler::Result::refused);

	CHECK(assembler.add({"x", "0", "0", ""}, id, data) == FilePartAssembler::Result::refused);
	CHECK(assembler.add({"x", "2", "2", ""}, id, data) == FilePartAssembler::Result::refused);
	CHECK(assembler.add({"x", "0", "1", "!!!!"}, id, data) == FilePartAssembler::Result::refused);
	CHECK(assembler.add({"x", "zero", "1", ""}, id, data) == FilePartAssembler::Result::refused);
	CHECK(assembler.add({}, id, data) == FilePartAssembler::Result::refused);
}
} // namespace

int main()
{
	testMessages();
	testBase64();
	testFileParts();
	return finishTests("test_tap_control");
}
