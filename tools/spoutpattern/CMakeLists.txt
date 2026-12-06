# A Spout sender that carries the RGBA test picture, so a run from a shared
# texture to an editor needs no other application. Windows.
set(MIKANTAP_SPOUT_SDK_DIR ${PROJECT_SOURCE_DIR}/deps/Spout2-2.007h/SPOUTSDK)

if(NOT EXISTS ${MIKANTAP_SPOUT_SDK_DIR}/SpoutDirectX/SpoutDX/SpoutDX.cpp)
	message(WARNING "spoutpattern is left out: the Spout SDK is not under deps/Spout2-2.007h (SetupDeps_x64.bat fetches it)")
	return()
endif()

# The parts of the Spout SDK its DirectX sender and receiver class needs, built
# from source as the SDK means them to be. They are not this project's code, so
# their warnings are not this project's to fix.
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

add_executable(spoutpattern
	main.cpp
)

mikantap_set_warnings(spoutpattern)
target_compile_definitions(spoutpattern PRIVATE NOMINMAX)
target_link_libraries(spoutpattern PRIVATE mikantap_spoutdx mikantap_testpicture winmm)
