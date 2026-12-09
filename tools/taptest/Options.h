#pragma once

#ifdef MIKANTAP_HAS_CODEC
#include "VideoCodec.h"
#else
constexpr const char* k_softwareEncoderName= "none";
#endif

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct Options
{
	// The bench command: encode and decode in one process, with no network.
	bool isBench= false;

	// Real video. The encoder is one createVideoEncoder knows by name.
	bool useRealVideo= false;
	std::string encoderName= k_softwareEncoderName;
	int videoWidth= 1920;
	int videoHeight= 1080;
	// The right half of the picture is a matte, as a color-and-alpha frame has.
	bool isAtlas= false;
	// See EncoderSettings for these three.
	std::string rateMode= "cbr";
	int bufferFrames= 0;
	int intraRefreshFrames= 0;
	// Bench only: feed frames at the frame rate, as a live source would, where
	// the default feeds them as fast as the encoder takes them.
	bool isBenchPaced= false;
	// Bench only: target bitrate as (second, kbps) pairs, a frame to ask for a
	// keyframe at, and a frame to withhold from the decoder. Below zero is never.
	std::vector<std::pair<int, int>> bitrateSteps;
	int forceKeyframeAt= -1;
	int dropFrameAt= -1;

	// Shared
	bool isHost= false;
	std::string lobbyCode;
	std::string relayUrl= "wss://relay.mikanxr.org";
	std::string iceServersPath;
	bool forceRelay= false;
	int seconds= 60;
	std::string csvPath;
	// The receiver tells the sender what bitrate to use, and the sender follows.
	// Off holds the rate at bitrateKbps throughout. Set the same on both ends.
	bool adapt= true;
	int floorKbps= 300;
	// The rate when not adapting, and the ceiling when adapting.
	int bitrateKbps= 8000;
	int startBitrateKbps= 1000;

	// Sender
	int fps= 60;
	// Frames between scheduled keyframes. 0 sends a keyframe only when asked.
	int keyframeInterval= 0;
	// Keyframe size as a multiple of a normal frame.
	double keyframeRatio= 20.0;

	// Receiver
	double dropPercent= 0.0;
	uint32_t dropSeed= 1;
	// The receiver never asks for a lost packet again.
	bool disableRetransmission= false;
	std::string timelinePath;
	// An emulated bottleneck in front of the receiver: pairs of (second, kbps),
	// the first at second 0. Empty is no limit.
	std::vector<std::pair<int, int>> linkSteps;
	// The bottleneck's queue, as time at its current rate.
	int linkQueueMs= 200;
};
