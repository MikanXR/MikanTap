#pragma once

// Profiler zones for the Tracy profiler. A build without MIKANTAP_TRACY, which
// is every build that does not ask for it, includes no Tracy header and these
// are nothing.
//
// The client listens on this machine alone, on port 8288, and collects nothing
// until a viewer connects.

#ifdef MIKANTAP_TRACY

#include <tracy/Tracy.hpp>

// The time from here to the end of the scope, under a name
#define MIKANTAP_ZONE(name) ZoneScopedN(name)
// The name the calling thread is shown under
#define MIKANTAP_THREAD_NAME(name) tracy::SetThreadName(name)
// The end of one sent frame, which the viewer measures frames by
#define MIKANTAP_FRAME_SENT() FrameMarkNamed("frame sent")
// A point in time with a fixed text
#define MIKANTAP_EVENT(text) TracyMessageL(text)
// A number that changes over time, drawn as a graph
#define MIKANTAP_PLOT(name, value) TracyPlot(name, value)

#else

#define MIKANTAP_ZONE(name)
#define MIKANTAP_THREAD_NAME(name)
#define MIKANTAP_FRAME_SENT()
#define MIKANTAP_EVENT(text)
#define MIKANTAP_PLOT(name, value)

#endif
