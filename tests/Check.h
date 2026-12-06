#pragma once

#include <chrono>
#include <cstdio>
#include <thread>

// The whole of the test framework: a check that prints and counts a failure,
// and a wait with a time limit so a failure cannot hang the run.

inline int g_failedChecks= 0;

#define CHECK(condition)                                                                                               \
	do                                                                                                                 \
	{                                                                                                                  \
		if (!(condition))                                                                                              \
		{                                                                                                              \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition);                                         \
			std::fflush(stdout);                                                                                       \
			g_failedChecks++;                                                                                          \
		}                                                                                                              \
	} while (false)

// Polls until the condition holds or the time is up. Returns whether it held.
template <typename Condition>
bool waitFor(Condition condition, int timeoutMs)
{
	const auto deadline= std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

	while (!condition())
	{
		if (std::chrono::steady_clock::now() >= deadline)
		{
			return false;
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	return true;
}

inline int finishTests(const char* name)
{
	std::printf("%s: %s\n", name, g_failedChecks == 0 ? "passed" : "FAILED");
	return g_failedChecks == 0 ? 0 : 1;
}
