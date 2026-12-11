# H.264 encoders and the decoder, behind the interfaces in VideoCodec.h, and the
# picture layer over a link, in TapVideo.h. The atlas and the picture layer are
# the same code everywhere, and NVIDIA's encoder is on Windows and Linux.
# Windows reaches the other encoders and the decoder through Media Foundation
# and draws the atlas with Direct3D 11. Linux reaches them through libavcodec
# and draws the atlas with OpenGL. macOS has VideoToolbox for both and draws
# the atlas with Metal.
add_library(mikantap_codec STATIC
	Atlas.cpp
	CardClock.cpp
	TapReceiver.cpp
	TapSender.cpp
)

if(WIN32)
	target_sources(mikantap_codec PRIVATE
		GpuAtlas.cpp
		MfDecoder.cpp
		MfEncoder.cpp
		NvencEncoder.cpp
	)
elseif(APPLE)
	target_sources(mikantap_codec PRIVATE
		MetalAtlas.mm
		VtDecoder.cpp
		VtEncoder.cpp
	)
	# The Metal objects are kept alive by the members that hold them.
	set_source_files_properties(MetalAtlas.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
else()
	target_sources(mikantap_codec PRIVATE
		AvDecoder.cpp
		AvEncoder.cpp
		GlAtlas.cpp
		NvencEncoder.cpp
	)
endif()

target_include_directories(mikantap_codec
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	# nvEncodeAPI.h, when present. Without it the NVIDIA encoder builds to a stub.
	PRIVATE ${MIKANTAP_NVENC_INCLUDE_DIR}
)

mikantap_set_warnings(mikantap_codec)
# TapVideo.h shows the link's types, so whoever uses it needs the transport too.
target_link_libraries(mikantap_codec PUBLIC mikantap_transport)

if(WIN32)
	target_compile_definitions(mikantap_codec PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
	target_link_libraries(mikantap_codec PUBLIC mfplat mfuuid mf wmcodecdspuuid strmiids ole32 d3d11 d3dcompiler dxgi)
elseif(APPLE)
	# Frameworks of the system, so nothing is carried for them
	target_link_libraries(mikantap_codec PUBLIC
		"-framework VideoToolbox"
		"-framework CoreMedia"
		"-framework CoreVideo"
		"-framework CoreFoundation"
		"-framework Foundation"
		"-framework IOSurface"
		"-framework Metal"
	)
else()
	# The system's FFmpeg libraries, which carry x264, the VAAPI encoder and the
	# H.264 decoder
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(MIKANTAP_AV REQUIRED IMPORTED_TARGET libavcodec libavutil)
	target_link_libraries(mikantap_codec PRIVATE PkgConfig::MIKANTAP_AV ${CMAKE_DL_LIBS})
	# OpenGL on an EGL device with no window, for the atlas pass. Public, since
	# whoever hands the pass a texture makes it with the same libraries.
	find_package(OpenGL REQUIRED COMPONENTS OpenGL EGL)
	target_link_libraries(mikantap_codec PUBLIC OpenGL::OpenGL OpenGL::EGL)
endif()
