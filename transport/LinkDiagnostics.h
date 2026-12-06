#pragma once

#include "TapLink.h"

#include <cstdint>
#include <string>

// A closer look inside a link than LinkStats gives, for measuring tools and
// tests. Nothing here is needed to use a link.

namespace mikantap
{
struct ReceiverDiagnostics
{
	// Video packets that reached this end, retransmissions among them, after
	// whatever the test hooks dropped
	uint64_t packetsReceived= 0;
	// How many of those came as retransmissions
	uint64_t packetsRetransmitted= 0;
	// Counted by the test hooks, and zero without them
	uint64_t packetsSeenByHooks= 0;
	uint64_t packetsDroppedByHooks= 0;
	uint64_t packetsDroppedBySlowLink= 0;
	uint64_t packetsOutOfOrder= 0;
	// Packets no retransmission brought back in time
	uint64_t packetsGivenUp= 0;
	// Frames handed to onFrame with bytes missing
	uint64_t framesDamaged= 0;
	// Frames that never arrived, by the gaps in the frame index
	uint64_t framesMissing= 0;
	// Frames dropped because their tag could not be read
	uint64_t framesUntagged= 0;
	// Frames dropped because a later one had already been handed on
	uint64_t framesLate= 0;
	// Frames with no arrival time on record, so the rate controller timed
	// them from when they were handed on. Expected to be 0.
	uint64_t framesWithoutArrivalTime= 0;
	uint64_t rateBackoffs= 0;
	// One line each, for a printed summary
	std::string reorderReport;
	std::string rateReport;
};

ReceiverDiagnostics getReceiverDiagnostics(const ReceiverLink& link);

// Writes the rate controller's state, one row a second, as CSV.
bool writeRateTimeline(const ReceiverLink& link, const std::string& path);

struct SenderDiagnostics
{
	// Times a second with no bitrate request cut the rate
	uint64_t silenceCuts= 0;
};

SenderDiagnostics getSenderDiagnostics(const SenderLink& link);
} // namespace mikantap
