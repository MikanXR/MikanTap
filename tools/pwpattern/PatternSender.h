#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Publishes pictures as PipeWire video nodes, the way the Mikan client library
// does: one node for each picture, frames in memory the receiver maps, each
// frame stamped with an index, and a frame sent only when there is one. For the
// test sender and the tests. Linux.

namespace mikantap
{
struct PatternNode
{
	std::string name;
	int width= 0;
	int height= 0;
	// Publish the bytes of a pixel as blue, green, red, alpha
	bool isBgra= false;
};

class PatternSender
{
public:
	// Empty, with the reason, when the PipeWire daemon cannot be reached
	static std::unique_ptr<PatternSender> create(const std::vector<PatternNode>& nodes, std::string& error);

	virtual ~PatternSender()= default;

	// Publishes one frame on every node under this index. pixels has one RGBA
	// picture for each node, rows packed, first row at the top. Returns how
	// many nodes took the frame: a node nothing reads takes none, and neither
	// does one whose receiver holds every buffer it has.
	virtual int publish(const std::vector<const uint8_t*>& pixels, int64_t sequence)= 0;

	// How many nodes a receiver is linked to and reading
	virtual int countStreaming()= 0;
};
} // namespace mikantap
