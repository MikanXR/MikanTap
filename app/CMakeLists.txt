# The MikanTap app: reads a Spout2 sender and sends its pictures to a MikanXR
# editor.

# The single-header JSON library, under thirdparty/. Its warnings are not this
# project's to fix, so it is included as a system header.
add_library(mikantap_nlohmann_json INTERFACE)
target_include_directories(mikantap_nlohmann_json SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/thirdparty/nlohmann_json)

if(NOT MIKANTAP_BUILD_APP OR NOT WIN32)
	return()
endif()

include(${PROJECT_SOURCE_DIR}/cmake/SpoutDX.cmake)

if(NOT TARGET mikantap_spoutdx)
	message(WARNING "the MikanTap app is left out: the Spout SDK is not under deps/Spout2-2.007h (SetupDeps_x64.bat fetches it)")
	return()
endif()

# Dear ImGui with its Win32 and Direct3D 11 backends, under thirdparty/. Built
# at its own warning level.
set(MIKANTAP_IMGUI_DIR ${PROJECT_SOURCE_DIR}/thirdparty/imgui)

add_library(mikantap_imgui STATIC
	${MIKANTAP_IMGUI_DIR}/imgui.cpp
	${MIKANTAP_IMGUI_DIR}/imgui_draw.cpp
	${MIKANTAP_IMGUI_DIR}/imgui_tables.cpp
	${MIKANTAP_IMGUI_DIR}/imgui_widgets.cpp
	${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_dx11.cpp
	${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_win32.cpp
)

target_include_directories(mikantap_imgui SYSTEM PUBLIC ${MIKANTAP_IMGUI_DIR} ${MIKANTAP_IMGUI_DIR}/backends)
# The demo window is left out of the copy.
target_compile_definitions(mikantap_imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS)
target_link_libraries(mikantap_imgui PUBLIC d3d11 d3dcompiler dxgi dwmapi)

# The folder the app icon is taken from. The repository carries a generic one.
# An official build supplies the MikanTap set, which is not part of this
# repository, either by path or as a checkout at branding/official.
set(MIKANTAP_BRANDING_DIR "" CACHE PATH "Folder holding icon.ico. Empty selects branding/official/mikantap when it holds one, else branding/generic")

if(MIKANTAP_BRANDING_DIR)
	set(MIKANTAP_BRANDING_PATH "${MIKANTAP_BRANDING_DIR}")
elseif(EXISTS "${PROJECT_SOURCE_DIR}/branding/official/mikantap/icon.ico")
	set(MIKANTAP_BRANDING_PATH "${PROJECT_SOURCE_DIR}/branding/official/mikantap")
else()
	set(MIKANTAP_BRANDING_PATH "${PROJECT_SOURCE_DIR}/branding/generic")
endif()

file(TO_CMAKE_PATH "${MIKANTAP_BRANDING_PATH}" MIKANTAP_BRANDING_PATH)
set(MIKANTAP_BRANDING_ICON "${MIKANTAP_BRANDING_PATH}/icon.ico")

if(NOT EXISTS "${MIKANTAP_BRANDING_ICON}")
	message(FATAL_ERROR "Branding file not found: ${MIKANTAP_BRANDING_ICON}")
endif()

message(STATUS "Branding: ${MIKANTAP_BRANDING_PATH}")

# The font the window draws its text in, the one the MikanXR editor uses.
set(MIKANTAP_UI_FONT "${PROJECT_SOURCE_DIR}/thirdparty/fonts/MochiyPopOne/MochiyPopOne-Regular.ttf")

# The icon and the font are compiled into the executable through this resource
# script, so neither is copied beside it. The script also carries the version
# Explorer shows for the file.
set(MIKANTAP_RESOURCES_RC ${CMAKE_CURRENT_BINARY_DIR}/MikanTap.rc)
configure_file(MikanTap.rc.in ${MIKANTAP_RESOURCES_RC} @ONLY)
# The resource compiler does not report either file as an input of the script.
set_source_files_properties(${MIKANTAP_RESOURCES_RC} PROPERTIES
	OBJECT_DEPENDS "${MIKANTAP_BRANDING_ICON};${MIKANTAP_UI_FONT}")

# cpp-httplib is one header, for the files a Mikan client fetches from the editor
add_library(mikantap_httplib INTERFACE)
target_include_directories(mikantap_httplib SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/thirdparty/cpp-httplib)

add_executable(MikanTap
	AppSettings.cpp
	CaptureSource.cpp
	ClientProxy.cpp
	GeometryServer.cpp
	Headless.cpp
	SpoutCapture.cpp
	TapSession.cpp
	TapTheme.cpp
	TapWindow.cpp
	main.cpp
	${MIKANTAP_RESOURCES_RC}
)

mikantap_set_warnings(MikanTap)
target_compile_definitions(MikanTap PRIVATE MIKANTAP_VERSION="${PROJECT_VERSION}")
target_link_libraries(MikanTap PRIVATE
	mikantap_codec
	mikantap_httplib
	mikantap_imgui
	mikantap_nlohmann_json
	mikantap_spoutdx
	mikantap_testpicture
	shell32
	ole32
	winmm
)

# The prebuilt libdatachannel is a DLL, which has to sit beside the executable.
add_custom_command(TARGET MikanTap POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		$<TARGET_FILE:LibDataChannel::LibDataChannel>
		$<TARGET_FILE_DIR:MikanTap>
)
