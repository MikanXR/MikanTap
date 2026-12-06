# The measuring harness: a host and a joiner over the real transport, and a
# no-network bench for the encoders and the decoder.
add_executable(taptest
	main.cpp
	PeerSession.cpp
	Stats.cpp
	SyntheticVideo.cpp
	TestPattern.cpp
)

mikantap_set_warnings(taptest)
target_link_libraries(taptest PRIVATE mikantap_transport)

if(WIN32)
	target_sources(taptest PRIVATE
		Bench.cpp
		PictureChecker.cpp
	)
	target_compile_definitions(taptest PRIVATE MIKANTAP_HAS_CODEC)
	target_link_libraries(taptest PRIVATE mikantap_codec winmm)

	# The prebuilt libdatachannel is a DLL, which has to sit beside the executable.
	add_custom_command(TARGET taptest POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			$<TARGET_FILE:LibDataChannel::LibDataChannel>
			$<TARGET_FILE_DIR:taptest>
	)
endif()
