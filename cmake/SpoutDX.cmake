# The parts of the Spout SDK its DirectX sender and receiver class needs, built
# from source as the SDK means them to be, for spoutpattern and the app. They
# are not this project's code, so their warnings are not this project's to fix.
#
# Defines mikantap_spoutdx when the SDK is under deps/, and leaves it undefined
# otherwise. Windows.
set(MIKANTAP_SPOUT_SDK_DIR ${PROJECT_SOURCE_DIR}/deps/Spout2-2.007h/SPOUTSDK)

if(NOT TARGET mikantap_spoutdx AND EXISTS ${MIKANTAP_SPOUT_SDK_DIR}/SpoutDirectX/SpoutDX/SpoutDX.cpp)
	add_library(mikantap_spoutdx STATIC
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutDirectX/SpoutDX/SpoutDX.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutCopy.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutDirectX.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutFrameCount.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutSenderNames.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutSharedMemory.cpp
		${MIKANTAP_SPOUT_SDK_DIR}/SpoutGL/SpoutUtils.cpp
	)

	target_include_directories(mikantap_spoutdx SYSTEM PUBLIC ${MIKANTAP_SPOUT_SDK_DIR}/SpoutDirectX/SpoutDX)
	target_link_libraries(mikantap_spoutdx PUBLIC d3d11 dxgi shlwapi shell32 advapi32 version winmm)

	if(MSVC)
		target_compile_options(mikantap_spoutdx PRIVATE /W0)
	endif()
endif()
