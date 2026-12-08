# H.264 encoders and the decoder, behind the interfaces in VideoCodec.h, and the
# picture layer over a link, in TapVideo.h. Windows.
add_library(mikantap_codec STATIC
	Atlas.cpp
	GpuAtlas.cpp
	MfDecoder.cpp
	MfEncoder.cpp
	NvencEncoder.cpp
	TapReceiver.cpp
	TapSender.cpp
)

target_include_directories(mikantap_codec
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	# nvEncodeAPI.h, when present. Without it the NVIDIA encoder builds to a stub.
	PRIVATE ${MIKANTAP_NVENC_INCLUDE_DIR}
)

mikantap_set_warnings(mikantap_codec)
target_compile_definitions(mikantap_codec PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
# TapVideo.h shows the link's types, so whoever uses it needs the transport too.
target_link_libraries(mikantap_codec PUBLIC mikantap_transport mfplat mfuuid mf wmcodecdspuuid strmiids ole32 d3d11 d3dcompiler dxgi)
