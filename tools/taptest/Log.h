#pragma once

#include "Clock.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>

using mikantap::nowMicros;

// One line on standard output, led by the seconds since the first line.
inline void logLine(const char* format, ...)
{
	static std::mutex mutex;
	static const int64_t start= nowMicros();

	std::lock_guard<std::mutex> lock(mutex);

	std::printf("[%8.3f] ", double(nowMicros() - start) / 1e6);

	va_list args;
	va_start(args, format);
	std::vprintf(format, args);
	va_end(args);

	std::printf("\n");
	std::fflush(stdout);
}
