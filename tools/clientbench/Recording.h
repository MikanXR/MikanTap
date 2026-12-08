#pragma once

#include <cstdint>
#include <string>
#include <vector>

// A client's published pictures kept on disk: one file a buffer, each a run of
// 8-bit RGBA frames of one size, first row at the top.
struct RecordedStream
{
	int width= 0;
	int height= 0;
	int frameCount= 0;
	// frameCount frames of width * height * 4 bytes each
	std::vector<uint8_t> pixels;

	const uint8_t* frame(int index) const { return pixels.data() + size_t(index) * frameBytes(); }
	size_t frameBytes() const { return size_t(width) * size_t(height) * 4; }
};

// Appends frames to a stream file as they are captured, so a long recording
// is never held in memory
class StreamWriter
{
public:
	~StreamWriter();

	bool open(const std::string& path, int width, int height);
	bool append(const std::vector<uint8_t>& rgba);
	// Writes the frame count into the header
	bool close();

	int frameCount() const { return m_frameCount; }

private:
	void* m_file= nullptr;
	int m_frameCount= 0;
};

// Reads at most maxFrames frames, starting at firstFrame
bool readStream(const std::string& path, int firstFrame, int maxFrames, RecordedStream& outStream, std::string& error);
