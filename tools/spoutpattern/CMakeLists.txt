# A Spout sender that carries the RGBA test picture, so a run from a shared
# texture to an editor needs no other application. Windows.
include(${PROJECT_SOURCE_DIR}/cmake/SpoutDX.cmake)

if(NOT TARGET mikantap_spoutdx)
	message(WARNING "spoutpattern is left out: the Spout SDK is not under deps/Spout2-2.007h (SetupDeps_x64.bat fetches it)")
	return()
endif()

add_executable(spoutpattern
	main.cpp
)

mikantap_set_warnings(spoutpattern)
target_compile_definitions(spoutpattern PRIVATE NOMINMAX)
target_link_libraries(spoutpattern PRIVATE mikantap_spoutdx mikantap_testpicture winmm)
