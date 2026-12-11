# The connection between a tap and an editor: the lobby clients, the two ends of
# the link, the pieces of the media path that sit around libdatachannel, and the
# frame tag. Portable.
add_library(mikantap_transport STATIC
	InMemorySignaling.cpp
	LinkBase.cpp
	ReceiverLink.cpp
	RelayFrames.cpp
	RelaySignaling.cpp
	SenderLink.cpp
	TapControl.cpp
)

mikantap_set_warnings(mikantap_transport)
target_include_directories(mikantap_transport PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mikantap_transport PUBLIC ${MIKANTAP_LIBDATACHANNEL_TARGET} mikantap_profiler)

if(WIN32)
	target_compile_definitions(mikantap_transport PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
	# The receiving end asks the system for a fine timer.
	target_link_libraries(mikantap_transport PUBLIC winmm)
else()
	find_package(Threads REQUIRED)
	target_link_libraries(mikantap_transport PUBLIC Threads::Threads)
endif()
