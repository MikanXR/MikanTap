#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// What a tap and an editor say to each other on a link's message channel that
// is not a Mikan client's own traffic. A client's requests, replies and events
// are JSON and cross as they are. A control message is one line of words that
// starts with a prefix no JSON text can start with.
//
// The control messages:
//   get <id> <path>                      the tap asks for a file the editor serves
//   part <id> <index> <count> <base64>   one chunk of that file, in order from 0
//   fail <id> <reason...>                the editor has no such file to give
//   can <ability>                        the tap says what it can do, once connected
//
// An end passes over a message whose verb it does not know. The one ability so
// far is "pair": the tap sends each of a client's frames with the index the
// client published it under, so the editor may send that client frame events.

namespace mikantap
{
struct ControlMessage
{
	std::string verb;
	// The words after the verb. The last one holds the rest of the line, spaces
	// and all, when the message has more words than its verb is known to take.
	std::vector<std::string> words;
};

bool isControlMessage(const std::string& message);

// The prefix, the verb and the words, each separated by one space. A word
// other than the last must hold no space.
std::string formatControlMessage(const std::string& verb, const std::vector<std::string>& words);

// False when the message is not a control message or names no verb. At most
// maxWords words are split off, and the last takes the rest of the line.
bool parseControlMessage(const std::string& message, size_t maxWords, ControlMessage& outMessage);

std::string encodeBase64(const uint8_t* data, size_t size);
// False when the text is not base64
bool decodeBase64(const std::string& text, std::vector<uint8_t>& outData);

constexpr const char* k_controlVerbCan= "can";
constexpr const char* k_controlAbilityPair= "pair";

// The largest piece of a file one part message carries, before base64. A
// message stays well under what a data channel takes in one piece.
constexpr size_t k_controlChunkBytes= 32 * 1024;
// A file larger than this is not sent
constexpr size_t k_controlMaxFileBytes= 64 * 1024 * 1024;

// The part messages that carry a file, in order. An empty file is one part.
std::vector<std::string> formatFileParts(const std::string& id, const uint8_t* data, size_t size);

// Puts files back together from their parts, any number at once by id
class FilePartAssembler
{
public:
	enum class Result
	{
		// The part was taken and more are to come
		partial,
		// The part was the last and outData is the whole file
		complete,
		// The part was out of order, malformed or past the size limit. What
		// had arrived under its id is dropped.
		refused,
	};

	// words are a part message's: id, index, count, base64
	Result add(const std::vector<std::string>& words, std::string& outId, std::vector<uint8_t>& outData);

	// Forgets a file that will not finish
	void drop(const std::string& id);

private:
	struct Pending
	{
		size_t nextIndex= 0;
		size_t count= 0;
		std::vector<uint8_t> data;
	};

	std::map<std::string, Pending> m_pending;
};
} // namespace mikantap
