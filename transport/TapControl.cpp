#include "TapControl.h"

#include <algorithm>
#include <cstdlib>

namespace mikantap
{
namespace
{
// A record separator, which no JSON text starts with, then the word that sets
// these apart from the link's own messages
const std::string k_prefix= "\x1E"
							"tap ";

const char k_base64Digits[]= "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int valueOfBase64Digit(char digit)
{
	if (digit >= 'A' && digit <= 'Z')
	{
		return digit - 'A';
	}

	if (digit >= 'a' && digit <= 'z')
	{
		return digit - 'a' + 26;
	}

	if (digit >= '0' && digit <= '9')
	{
		return digit - '0' + 52;
	}

	return digit == '+' ? 62 : (digit == '/' ? 63 : -1);
}

bool parseCount(const std::string& word, size_t& outValue)
{
	if (word.empty() || word.size() > 9
		|| !std::all_of(word.begin(), word.end(), [](char c) { return c >= '0' && c <= '9'; }))
	{
		return false;
	}

	outValue= size_t(std::strtoul(word.c_str(), nullptr, 10));
	return true;
}
} // namespace

bool isControlMessage(const std::string& message) { return message.compare(0, k_prefix.size(), k_prefix) == 0; }

std::string formatControlMessage(const std::string& verb, const std::vector<std::string>& words)
{
	std::string message= k_prefix + verb;

	for (const std::string& word : words)
	{
		message+= ' ';
		message+= word;
	}

	return message;
}

bool parseControlMessage(const std::string& message, size_t maxWords, ControlMessage& outMessage)
{
	if (!isControlMessage(message))
	{
		return false;
	}

	size_t at= k_prefix.size();
	const size_t verbEnd= std::min(message.find(' ', at), message.size());

	outMessage.verb= message.substr(at, verbEnd - at);
	outMessage.words.clear();
	at= verbEnd;

	while (at < message.size() && outMessage.words.size() < maxWords)
	{
		// Past the space that ended the word before
		at++;

		const bool isLast= outMessage.words.size() + 1 == maxWords;
		const size_t wordEnd= isLast ? message.size() : std::min(message.find(' ', at), message.size());

		outMessage.words.push_back(message.substr(at, wordEnd - at));
		at= wordEnd;
	}

	return !outMessage.verb.empty();
}

std::string encodeBase64(const uint8_t* data, size_t size)
{
	std::string text;

	text.reserve((size + 2) / 3 * 4);

	for (size_t at= 0; at < size; at+= 3)
	{
		const size_t left= size - at;
		const uint32_t group= (uint32_t(data[at]) << 16) | (left > 1 ? uint32_t(data[at + 1]) << 8 : 0)
							  | (left > 2 ? uint32_t(data[at + 2]) : 0);

		text+= k_base64Digits[(group >> 18) & 63];
		text+= k_base64Digits[(group >> 12) & 63];
		text+= left > 1 ? k_base64Digits[(group >> 6) & 63] : '=';
		text+= left > 2 ? k_base64Digits[group & 63] : '=';
	}

	return text;
}

bool decodeBase64(const std::string& text, std::vector<uint8_t>& outData)
{
	outData.clear();

	if (text.size() % 4 != 0)
	{
		return false;
	}

	outData.reserve(text.size() / 4 * 3);

	for (size_t at= 0; at < text.size(); at+= 4)
	{
		const bool isLastGroup= at + 4 == text.size();
		const int padding= text[at + 3] != '=' ? 0 : (text[at + 2] != '=' ? 1 : 2);
		int values[4]= {0, 0, 0, 0};

		if (padding > 0 && !isLastGroup)
		{
			return false;
		}

		for (int index= 0; index < 4 - padding; index++)
		{
			values[index]= valueOfBase64Digit(text[at + size_t(index)]);

			if (values[index] < 0)
			{
				return false;
			}
		}

		const uint32_t group= (uint32_t(values[0]) << 18) | (uint32_t(values[1]) << 12) | (uint32_t(values[2]) << 6)
							  | uint32_t(values[3]);

		outData.push_back(uint8_t(group >> 16));

		if (padding < 2)
		{
			outData.push_back(uint8_t(group >> 8));
		}

		if (padding < 1)
		{
			outData.push_back(uint8_t(group));
		}
	}

	return true;
}

std::vector<std::string> formatFileParts(const std::string& id, const uint8_t* data, size_t size)
{
	const size_t count= std::max<size_t>(1, (size + k_controlChunkBytes - 1) / k_controlChunkBytes);
	std::vector<std::string> parts;

	parts.reserve(count);

	for (size_t index= 0; index < count; index++)
	{
		const size_t first= index * k_controlChunkBytes;
		const size_t length= std::min(k_controlChunkBytes, size - first);

		parts.push_back(formatControlMessage(
			"part", {id, std::to_string(index), std::to_string(count), encodeBase64(data + first, length)}));
	}

	return parts;
}

FilePartAssembler::Result FilePartAssembler::add(const std::vector<std::string>& words, std::string& outId,
												 std::vector<uint8_t>& outData)
{
	size_t index= 0;
	size_t count= 0;
	std::vector<uint8_t> chunk;

	if (words.empty())
	{
		return Result::refused;
	}

	outId= words[0];

	// An empty file's one part has no fourth word.
	if (words.size() < 3 || !parseCount(words[1], index) || !parseCount(words[2], count) || count == 0 || index >= count
		|| !decodeBase64(words.size() > 3 ? words[3] : std::string(), chunk) || chunk.size() > k_controlChunkBytes)
	{
		m_pending.erase(outId);
		return Result::refused;
	}

	Pending& pending= m_pending[outId];

	if (index == 0)
	{
		pending= Pending();
		pending.count= count;
	}

	if (index != pending.nextIndex || count != pending.count
		|| pending.data.size() + chunk.size() > k_controlMaxFileBytes)
	{
		m_pending.erase(outId);
		return Result::refused;
	}

	pending.data.insert(pending.data.end(), chunk.begin(), chunk.end());
	pending.nextIndex++;

	if (pending.nextIndex < pending.count)
	{
		return Result::partial;
	}

	outData= std::move(pending.data);
	m_pending.erase(outId);
	return Result::complete;
}

void FilePartAssembler::drop(const std::string& id) { m_pending.erase(id); }
} // namespace mikantap
