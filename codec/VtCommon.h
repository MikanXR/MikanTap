#pragma once

// What the VideoToolbox encoder and decoder share. macOS.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstdint>
#include <string>
#include <utility>

namespace mikantap
{
// One reference to a Core Foundation object, let go when this goes. It takes
// over the reference a Create or Copy call gave.
template <typename Ref>
class CfHolder
{
public:
	CfHolder()= default;
	explicit CfHolder(Ref object)
		: m_object(object)
	{}

	~CfHolder() { reset(); }

	CfHolder(const CfHolder&)= delete;
	CfHolder& operator=(const CfHolder&)= delete;

	CfHolder(CfHolder&& other) noexcept
		: m_object(std::exchange(other.m_object, nullptr))
	{}

	CfHolder& operator=(CfHolder&& other) noexcept
	{
		if (this != &other)
		{
			reset(std::exchange(other.m_object, nullptr));
		}

		return *this;
	}

	void reset(Ref object= nullptr)
	{
		if (m_object != nullptr)
		{
			CFRelease(m_object);
		}

		m_object= object;
	}

	Ref get() const { return m_object; }
	// Where a Create call writes the object it gives. Whatever was held goes.
	Ref* put()
	{
		reset();
		return &m_object;
	}

	explicit operator bool() const { return m_object != nullptr; }

private:
	Ref m_object= nullptr;
};

inline std::string vtErrorText(const char* what, OSStatus status)
{
	return std::string(what) + " failed (" + std::to_string(int(status)) + ")";
}

inline CfHolder<CFNumberRef> makeCfNumber(int value)
{
	return CfHolder<CFNumberRef>(CFNumberCreate(nullptr, kCFNumberIntType, &value));
}

inline CfHolder<CFNumberRef> makeCfNumber(double value)
{
	return CfHolder<CFNumberRef>(CFNumberCreate(nullptr, kCFNumberDoubleType, &value));
}

inline CfHolder<CFMutableDictionaryRef> makeCfDictionary()
{
	return CfHolder<CFMutableDictionaryRef>(
		CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}

// NV12 whose luma runs from 16 to 235, which is what an atlas is packed as.
// Named to the encoder so that it changes no value on the way in.
constexpr OSType k_vtAtlasPixelFormat= kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

// A frame index rides through a session as the pointer it hands back with the
// frame, so no list of what is in flight is kept.
inline void* frameIndexToRefCon(uint32_t frameIndex) { return reinterpret_cast<void*>(uintptr_t(frameIndex)); }
inline uint32_t refConToFrameIndex(void* refCon) { return uint32_t(reinterpret_cast<uintptr_t>(refCon)); }
} // namespace mikantap
