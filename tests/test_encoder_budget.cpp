#include "Check.h"
#include "EncoderBudget.h"

#include <cmath>
#include <cstdint>

using mikantap::EncoderBudget;

namespace
{
constexpr int k_nominalFps= 60;
constexpr int k_targetKbps= 3000;

// Every test starts its clock here, well clear of zero.
constexpr int64_t k_start= 1000000;

// Submits pictures at a steady rate and returns the time after the last.
int64_t runPictures(EncoderBudget& budget, int64_t now, double picturesPerSecond, int count)
{
	const int64_t interval= int64_t(1000000.0 / picturesPerSecond);

	for (int index= 0; index < count; index++)
	{
		now+= interval;
		budget.addPicture(now);
	}

	return now;
}

bool isNear(int value, int expected, double share)
{
	return std::abs(value - expected) <= int(double(expected) * share);
}

// Pictures at the encoder's own rate ask it for the link's target.
void testNominalRate()
{
	EncoderBudget budget(k_nominalFps);

	CHECK(budget.getEncoderKbps(k_targetKbps) == k_targetKbps);

	runPictures(budget, k_start, 60.0, 120);

	CHECK(budget.getEncoderKbps(k_targetKbps) == k_targetKbps);
}

// Pictures at a third of the rate ask it for three times the target, so that
// what it sends adds up to the target.
void testSlowSource()
{
	EncoderBudget budget(k_nominalFps);

	runPictures(budget, k_start, 20.0, 120);

	CHECK(isNear(budget.getEncoderKbps(k_targetKbps), k_targetKbps * 3, 0.06));
	CHECK(std::abs(budget.getPictureRate() - 20.0) < 1.0);
}

// A source slower than the budget follows is held at the largest scale.
void testSlowestSource()
{
	EncoderBudget budget(k_nominalFps);

	runPictures(budget, k_start, 4.0, 120);

	CHECK(isNear(budget.getEncoderKbps(k_targetKbps), int(k_targetKbps * EncoderBudget::k_largestScale), 0.06));
}

// A source that speeds up is followed within a few pictures, so the encoder is
// not left asked for several times the target.
void testSpeedUp()
{
	EncoderBudget budget(k_nominalFps);

	int64_t now= runPictures(budget, k_start, 20.0, 120);

	runPictures(budget, now, 60.0, 6);

	CHECK(isNear(budget.getEncoderKbps(k_targetKbps), k_targetKbps, 0.10));
}

// One late picture among steady ones does not move the budget far.
void testOneLatePicture()
{
	EncoderBudget budget(k_nominalFps);

	int64_t now= runPictures(budget, k_start, 60.0, 120);

	now+= 100000;
	budget.addPicture(now);
	runPictures(budget, now, 60.0, 2);

	CHECK(isNear(budget.getEncoderKbps(k_targetKbps), k_targetKbps, 0.10));
}

// A pause in the pictures is not their rate.
void testPause()
{
	EncoderBudget budget(k_nominalFps);

	int64_t now= runPictures(budget, k_start, 60.0, 120);

	now+= 5000000;
	budget.addPicture(now);

	CHECK(budget.getEncoderKbps(k_targetKbps) == k_targetKbps);
}

// A new target is passed on at once, and a small drift of the rate is not.
void testChanges()
{
	EncoderBudget budget(k_nominalFps);

	int64_t now= runPictures(budget, k_start, 30.0, 120);
	const int before= budget.getEncoderKbps(k_targetKbps);

	CHECK(isNear(before, k_targetKbps * 2, 0.06));

	now= runPictures(budget, now, 29.5, 60);

	CHECK(budget.getEncoderKbps(k_targetKbps) == before);
	CHECK(isNear(budget.getEncoderKbps(k_targetKbps / 2), k_targetKbps, 0.06));
}
} // namespace

int main()
{
	testNominalRate();
	testSlowSource();
	testSlowestSource();
	testSpeedUp();
	testOneLatePicture();
	testPause();
	testChanges();

	if (g_failedChecks == 0)
	{
		std::printf("all encoder budget checks passed\n");
	}

	return g_failedChecks == 0 ? 0 : 1;
}
