# Measures what client mode needs before it is built: keeps a Mikan client's
# color, depth and shadow senders on disk, and runs the depth through candidate
# atlas layouts, an encoder and the decoder. Windows.
include(${PROJECT_SOURCE_DIR}/cmake/SpoutDX.cmake)

if(NOT TARGET mikantap_spoutdx)
	message(WARNING "clientbench is left out: the Spout SDK is not under deps/Spout2-2.007h (SetupDeps_x64.bat fetches it)")
	return()
endif()

add_executable(clientbench
	main.cpp
	DepthBench.cpp
	DepthCodec.cpp
	Record.cpp
	Recording.cpp
	${PROJECT_SOURCE_DIR}/app/CaptureStatus.cpp
	${PROJECT_SOURCE_DIR}/app/SpoutCapture.cpp
)

mikantap_set_warnings(clientbench)
target_compile_definitions(clientbench PRIVATE NOMINMAX)
target_include_directories(clientbench PRIVATE ${PROJECT_SOURCE_DIR}/app)
target_link_libraries(clientbench PRIVATE mikantap_codec mikantap_spoutdx winmm)

# The prebuilt libdatachannel is a DLL, which has to sit beside the executable.
add_custom_command(TARGET clientbench POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		$<TARGET_FILE:LibDataChannel::LibDataChannel>
		$<TARGET_FILE_DIR:clientbench>
)
