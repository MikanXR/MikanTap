#pragma once

#include <string>
#include <vector>

// Prints the names of the Spout senders running now
int runList();

// Writes color.rgba, depth.rgba and shadow.rgba under outDir from the senders
// <prefix>_color, <prefix>_depth and <prefix>_shadow. A fitWidth above zero fits
// each picture to that width before it is written.
int runRecord(const std::string& prefix, const std::string& outDir, int frames, int timeoutSeconds, int fitWidth);

struct DepthBenchOptions
{
	std::string inDir;
	std::string encoderName= "nvenc";
	int frames= 120;
	int fps= 60;
	// The camera's far plane less its near plane, to print errors as a length
	double rangeMeters= 19.9;
	std::vector<int> segments= {8, 16, 32, 64};
	std::vector<int> kbps= {4000, 8000, 16000};
	bool withFullTiles= false;
	// Score the atlas as packed, with no encode and decode between
	bool skipCodec= false;
	// Run only the half size tiles filled around what the client drew
	bool onlyFilledTiles= false;
	// Score every pixel that holds a surface, where the default scores only the
	// pixels the client drew color on
	bool scoreSurfaces= false;
	// Each recorded depth becomes depth * depthGain + depthOffset
	double depthGain= 1.0;
	double depthOffset= 0.0;
};

// Runs a recording's depth through each candidate layout, an encoder and the
// decoder, and prints how far the rebuilt depth is from the recorded depth
int runDepthBench(const DepthBenchOptions& options);
