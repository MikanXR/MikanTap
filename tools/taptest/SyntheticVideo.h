#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Frames shaped like an H.264 stream without an encoder: one NAL unit per frame,
// with a valid NAL header byte so the link packetizes it as it would real video,
// and a check of its own so the receiver can tell whether all of it arrived.
//
// Layout, as an Annex B access unit:
//   4 bytes   start code
//   1 byte    NAL header (IDR slice for a keyframe, non-IDR slice otherwise)
//   16 bytes  the filler's length and its CRC32, each as 8 hex digits
//   n bytes   filler, with no zero byte in it
//
// Nothing after the start code holds a zero byte, so nothing in the frame reads
// as another start code.

struct SyntheticFrameSizes
{
	size_t normalBytes= 0;
	size_t keyframeBytes= 0;
};

// Frame sizes that average out to the bitrate. With no scheduled keyframes every
// frame takes an equal share, and a requested keyframe is extra.
SyntheticFrameSizes computeFrameSizes(int bitrateKbps, int fps, int keyframeInterval, double keyframeRatio);

std::vector<uint8_t> buildSyntheticFrame(uint32_t frameIndex, bool isKeyframe, size_t totalBytes);

// Whether a received access unit holds a synthetic frame with every byte intact.
// The unit may hold other NAL units in front of the frame's own.
bool isSyntheticFrameComplete(const uint8_t* accessUnit, size_t size);
