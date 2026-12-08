#include "RelayFrames.h"

namespace mikantap::relay
{
namespace
{
const char* const k_codeAlphabet= "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

// Reads fields out of one frame. A read past the end marks the reader
// failed and yields zeros, so a caller checks once at the end.
class FrameReader
{
public:
	explicit FrameReader(const Frame& frame)
		: m_frame(frame)
	{
	}

	bool ok() const { return m_ok; }

	uint8_t u8() { return uint8_t(readInteger(1)); }
	uint16_t u16() { return uint16_t(readInteger(2)); }
	uint64_t u64() { return readInteger(8); }

	std::string str8() { return readString(u8()); }
	std::string str16() { return readString(u16()); }
	std::string rest() { return readString(m_frame.size() - m_offset); }

	void skipDataList()
	{
		const uint8_t count= u8();

		for (uint8_t index= 0; index < count && m_ok; index++)
		{
			str8();
			str16();
		}
	}

private:
	uint64_t readInteger(size_t width)
	{
		if (m_offset + width > m_frame.size())
		{
			m_ok= false;
			return 0;
		}

		uint64_t value= 0;

		for (size_t index= 0; index < width; index++)
		{
			value|= uint64_t(m_frame[m_offset + index]) << (8 * index);
		}

		m_offset+= width;
		return value;
	}

	std::string readString(size_t length)
	{
		if (!m_ok || m_offset + length > m_frame.size())
		{
			m_ok= false;
			return {};
		}

		std::string text(reinterpret_cast<const char*>(m_frame.data()) + m_offset, length);
		m_offset+= length;
		return text;
	}

	const Frame& m_frame;
	// Past the type byte
	size_t m_offset= 1;
	bool m_ok= true;
};

void appendU64(Frame& frame, uint64_t value)
{
	for (int index= 0; index < 8; index++)
	{
		frame.push_back(uint8_t(value >> (8 * index)));
	}
}

bool hasType(const Frame& frame, uint8_t type) { return !frame.empty() && frame[0] == type; }
} // namespace

Frame buildHello(uint16_t version, const uint8_t* secret, uint8_t memberCap, const std::string& name, uint8_t flags)
{
	// The relay takes a name of up to 63 bytes.
	const size_t nameSize= name.size() < 63 ? name.size() : 63;
	Frame frame;

	frame.push_back(k_frameHello);
	frame.push_back(uint8_t(version & 0xFF));
	frame.push_back(uint8_t(version >> 8));
	frame.insert(frame.end(), secret, secret + k_secretSize);
	frame.push_back(memberCap);
	frame.push_back(uint8_t(nameSize));
	frame.insert(frame.end(), name.begin(), name.begin() + ptrdiff_t(nameSize));

	if (version >= k_holdProtocolVersion)
	{
		frame.push_back(flags);
	}

	return frame;
}

Frame buildTurnRequest() { return Frame{k_frameTurnRequest}; }

Frame buildReliable(uint64_t member, const std::string& payload)
{
	Frame frame;

	frame.reserve(9 + payload.size());
	frame.push_back(k_frameReliable);
	appendU64(frame, member);
	frame.insert(frame.end(), payload.begin(), payload.end());
	return frame;
}

bool parseWelcome(const Frame& frame, Welcome& welcome)
{
	if (!hasType(frame, k_frameWelcome))
	{
		return false;
	}

	FrameReader reader(frame);

	welcome.version= reader.u16();
	welcome.entry.ownId= reader.u64();
	welcome.entry.code= codeOfLobby(reader.u64());
	welcome.entry.ownerId= reader.u64();
	reader.u8();
	welcome.dataCenter= reader.str8();
	welcome.entry.otherMembers.clear();

	const uint8_t memberCount= reader.u8();

	for (uint8_t index= 0; index < memberCount && reader.ok(); index++)
	{
		const uint64_t member= reader.u64();
		reader.str8();
		reader.skipDataList();

		// The list holds every member, this one included.
		if (member != welcome.entry.ownId)
		{
			welcome.entry.otherMembers.push_back(member);
		}
	}

	// The lobby's own data, which this client does not use
	reader.skipDataList();
	welcome.entry.isHeld= false;

	if (welcome.version >= k_holdProtocolVersion)
	{
		welcome.entry.isHeld= (reader.u8() & k_welcomeFlagHeld) != 0;
	}

	return reader.ok();
}

bool parseMember(const Frame& frame, uint8_t type, uint64_t& member)
{
	if (!hasType(frame, type))
	{
		return false;
	}

	FrameReader reader(frame);
	member= reader.u64();
	return reader.ok();
}

bool parseReliable(const Frame& frame, uint64_t& fromMember, std::string& payload)
{
	if (!hasType(frame, k_frameReliable))
	{
		return false;
	}

	FrameReader reader(frame);
	fromMember= reader.u64();
	payload= reader.rest();
	return reader.ok();
}

bool parseTurnServers(const Frame& frame, std::vector<IceServer>& servers)
{
	servers.clear();

	if (!hasType(frame, k_frameTurnServers))
	{
		return false;
	}

	FrameReader reader(frame);
	const uint8_t count= reader.u8();

	for (uint8_t index= 0; index < count && reader.ok(); index++)
	{
		IceServer server;
		const uint8_t kind= reader.u8();

		server.host= reader.str8();
		server.port= reader.u16();
		server.username= reader.str8();
		server.credential= reader.str16();

		if (reader.ok() && kind <= uint8_t(IceServer::Kind::turnTls))
		{
			server.kind= IceServer::Kind(kind);
			servers.push_back(std::move(server));
		}
	}

	if (!reader.ok())
	{
		servers.clear();
	}

	return reader.ok();
}

bool parseNotice(const Frame& frame, uint8_t type, uint8_t& code, std::string& text)
{
	if (!hasType(frame, type))
	{
		return false;
	}

	FrameReader reader(frame);
	code= reader.u8();
	text= reader.str8();
	return reader.ok();
}

std::string codeOfLobby(uint64_t lobbyId)
{
	std::string code;

	for (int index= 7; index >= 0; index--)
	{
		code+= k_codeAlphabet[(lobbyId >> (5 * index)) & 31];
	}

	return code;
}

bool parseSecret(const std::string& hex, uint8_t* secret)
{
	if (hex.size() != k_secretSize * 2)
	{
		return false;
	}

	const auto digit= [](char character) -> int
	{
		if (character >= '0' && character <= '9')
		{
			return character - '0';
		}

		if (character >= 'a' && character <= 'f')
		{
			return character - 'a' + 10;
		}

		if (character >= 'A' && character <= 'F')
		{
			return character - 'A' + 10;
		}

		return -1;
	};

	for (size_t index= 0; index < k_secretSize; index++)
	{
		const int high= digit(hex[index * 2]);
		const int low= digit(hex[index * 2 + 1]);

		if (high < 0 || low < 0)
		{
			return false;
		}

		secret[index]= uint8_t(high * 16 + low);
	}

	return true;
}
} // namespace mikantap::relay
