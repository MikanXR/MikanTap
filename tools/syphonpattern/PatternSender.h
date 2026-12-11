#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Publishes pictures as Syphon servers, the way the Mikan client library does:
// one server for each picture, drawn from a Metal texture whose first row is
// the top. For the test sender and the tests. macOS.
//
// Whoever looks for the servers hears of them on this process's main run loop,
// which has to be turning.

namespace mikantap
{
struct PatternServer
{
	std::string name;
	int width= 0;
	int height= 0;
};

class PatternSender
{
public:
	// Empty, with the reason, when the machine has no Metal device
	static std::unique_ptr<PatternSender> create(const std::vector<PatternServer>& servers, std::string& error);

	virtual ~PatternSender()= default;

	// Publishes one frame on every server, and returns once each server holds
	// it. pixels has one RGBA picture for each server, rows packed, first row
	// at the top.
	virtual void publish(const std::vector<const uint8_t*>& pixels)= 0;

	// How many servers a client is attached to
	virtual int countStreaming()= 0;
};
} // namespace mikantap
