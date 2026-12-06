# H.264 encoders and the decoder, behind the interfaces in VideoCodec.h. Windows.
add_library(mikantap_codec STATIC
	MfDecoder.cpp
	MfEncoder.cpp
	NvencEncoder.cpp
)

target_include_directories(mikantap_codec
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	# The frame tag and bitstream helpers
	PRIVATE ${CMAKE_SOURCE_DIR}/transport
	# nvEncodeAPI.h, when present. Without it the NVIDIA encoder builds to a stub.
	PRIVATE ${CMAKE_SOURCE_DIR}/deps/nvenc
)

target_compile_definitions(mikantap_codec PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(mikantap_codec PUBLIC mfplat mfuuid mf wmcodecdspuuid strmiids ole32 d3d11 dxgi)
