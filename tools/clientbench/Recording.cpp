#include "Recording.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace
{
constexpr char k_magic[4]= {'M', 'T', 'R', '1'};

struct Header
{
	char magic[4];
	int32_t width;
	int32_t height;
	int32_t frameCount;
};

std::FILE* asFile(void* file) { return static_cast<std::FILE*>(file); }
} // namespace

StreamWriter::~StreamWriter() { close(); }

bool StreamWriter::open(const std::string& path, int width, int height)
{
	std::FILE* file= nullptr;

	if (fopen_s(&file, path.c_str(), "wb") != 0 || file == nullptr)
	{
		return false;
	}

	Header header= {};
	std::memcpy(header.magic, k_magic, sizeof(k_magic));
	header.width= width;
	header.height= height;
	header.frameCount= 0;

	m_file= file;
	m_frameCount= 0;
	return std::fwrite(&header, sizeof(header), 1, file) == 1;
}

bool StreamWriter::append(const std::vector<uint8_t>& rgba)
{
	if (m_file == nullptr || std::fwrite(rgba.data(), 1, rgba.size(), asFile(m_file)) != rgba.size())
	{
		return false;
	}

	m_frameCount++;
	return true;
}

bool StreamWriter::close()
{
	if (m_file == nullptr)
	{
		return true;
	}

	std::FILE* file= asFile(m_file);
	const int32_t frameCount= m_frameCount;
	bool isWritten= std::fseek(file, long(offsetof(Header, frameCount)), SEEK_SET) == 0;

	isWritten= isWritten && std::fwrite(&frameCount, sizeof(frameCount), 1, file) == 1;
	std::fclose(file);
	m_file= nullptr;
	return isWritten;
}

bool readStream(const std::string& path, int firstFrame, int maxFrames, RecordedStream& outStream, std::string& error)
{
	std::FILE* file= nullptr;

	if (fopen_s(&file, path.c_str(), "rb") != 0 || file == nullptr)
	{
		error= "cannot open " + path;
		return false;
	}

	Header header= {};

	if (std::fread(&header, sizeof(header), 1, file) != 1 || std::memcmp(header.magic, k_magic, sizeof(k_magic)) != 0)
	{
		std::fclose(file);
		error= path + " is not a recorded stream";
		return false;
	}

	outStream.width= header.width;
	outStream.height= header.height;
	outStream.frameCount= std::max(0, std::min(maxFrames, header.frameCount - firstFrame));
	outStream.pixels.resize(outStream.frameBytes() * size_t(outStream.frameCount));

	const bool isRead=
		_fseeki64(file, int64_t(sizeof(header)) + int64_t(firstFrame) * int64_t(outStream.frameBytes()), SEEK_SET) == 0
		&& std::fread(outStream.pixels.data(), 1, outStream.pixels.size(), file) == outStream.pixels.size();

	std::fclose(file);

	if (!isRead)
	{
		error= path + " is shorter than its header says";
	}

	return isRead;
}
