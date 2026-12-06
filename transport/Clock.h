#pragma once

#include <chrono>
#include <cstdint>

namespace mikantap
{
// Microseconds on this process's steady clock. Values from two machines are
// only comparable through an offset one of them estimates.
inline int64_t nowMicros()
{
	using namespace std::chrono;
	return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
} // namespace mikantap
