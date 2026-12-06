#pragma once

#include "Options.h"

// Encodes the test pattern and decodes it again in one process, with no network,
// and prints what the encoder and decoder did: timing, frame sizes, how the
// output follows a change of bitrate, and how the picture scores.
int runBench(const Options& options);
