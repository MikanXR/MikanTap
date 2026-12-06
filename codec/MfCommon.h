#pragma once

#include <windows.h>

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

// Shared pieces of the Media Foundation encoder and decoder.

using Microsoft::WRL::ComPtr;

// Starts COM and Media Foundation for the process, once.
inline bool ensureMediaFoundation()
{
	static const bool isReady= []
	{
		const HRESULT com= CoInitializeEx(nullptr, COINIT_MULTITHREADED);

		if (FAILED(com) && com != RPC_E_CHANGED_MODE)
		{
			return false;
		}

		return SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
	}();

	return isReady;
}

inline std::string hresultText(const char* what, HRESULT result)
{
	char text[160];
	std::snprintf(text, sizeof(text), "%s failed (0x%08lX)", what, static_cast<unsigned long>(result));
	return text;
}

// Media Foundation counts time in units of 100 nanoseconds.
inline LONGLONG frameTime(uint32_t frameIndex, int fps) { return LONGLONG(frameIndex) * 10000000LL / fps; }

inline uint32_t frameIndexOfTime(LONGLONG time, int fps) { return uint32_t((time * fps + 5000000LL) / 10000000LL); }

inline std::string narrow(const wchar_t* wide)
{
	std::string text;

	for (; wide != nullptr && *wide != 0; wide++)
	{
		text.push_back(*wide < 128 ? char(*wide) : '?');
	}

	return text;
}
