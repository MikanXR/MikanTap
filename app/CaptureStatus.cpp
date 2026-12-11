#include "CaptureStatus.h"

namespace mikantap::app
{
const char* describeCaptureState(CaptureState state)
{
	switch (state)
	{
	case CaptureState::noSender:
		return "no sender of that name is running";
	case CaptureState::starting:
		return "starting";
	case CaptureState::capturing:
		return "capturing";
	case CaptureState::tooWide:
		return "the sender is too wide to send";
	case CaptureState::unsupportedFormat:
		return "the sender's texture format is not 8 bits a channel";
	case CaptureState::failed:
#ifdef _WIN32
		return "Direct3D 11 could not be opened";
#elif defined(__APPLE__)
		return "Metal could not be opened";
#else
		return "the PipeWire daemon could not be reached";
#endif
	}

	return "unknown";
}
} // namespace mikantap::app
