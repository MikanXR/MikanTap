# The MikanTap app: reads a sender and sends its pictures to a MikanXR editor.
# A sender is a Spout2 sender on Windows, a PipeWire video node on Linux and a
# Syphon server on macOS.

# The single-header JSON library, under thirdparty/. Its warnings are not this
# project's to fix, so it is included as a system header.
add_library(mikantap_nlohmann_json INTERFACE)
target_include_directories(mikantap_nlohmann_json SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/thirdparty/nlohmann_json)

if(NOT MIKANTAP_BUILD_APP)
	return()
endif()

# cpp-httplib is one header, for the files a Mikan client fetches from the editor
add_library(mikantap_httplib INTERFACE)
target_include_directories(mikantap_httplib SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/thirdparty/cpp-httplib)

# Dear ImGui, under thirdparty/. Built at its own warning level.
set(MIKANTAP_IMGUI_DIR ${PROJECT_SOURCE_DIR}/thirdparty/imgui)
# The font the window draws its text in, the one the MikanXR editor uses.
set(MIKANTAP_UI_FONT "${PROJECT_SOURCE_DIR}/thirdparty/fonts/MochiyPopOne/MochiyPopOne-Regular.ttf")

if(WIN32 OR APPLE)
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
endif()

if(APPLE)
	if(NOT TARGET mikantap_syphon)
		message(WARNING "the MikanTap app is left out: Syphon is not under deps/syphon (SetupDeps_macOS.sh builds it)")
		return()
	endif()

	enable_language(ASM)

	# Dear ImGui with its AppKit and Metal backends
	add_library(mikantap_imgui STATIC
		${MIKANTAP_IMGUI_DIR}/imgui.cpp
		${MIKANTAP_IMGUI_DIR}/imgui_draw.cpp
		${MIKANTAP_IMGUI_DIR}/imgui_tables.cpp
		${MIKANTAP_IMGUI_DIR}/imgui_widgets.cpp
		${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_metal.mm
		${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_osx.mm
	)

	set_source_files_properties(
		${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_metal.mm
		${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_osx.mm
		PROPERTIES COMPILE_OPTIONS -fobjc-arc)
	# The AppKit backend still names a call macOS has deprecated.
	target_compile_options(mikantap_imgui PRIVATE -Wno-deprecated-declarations)
	target_include_directories(mikantap_imgui SYSTEM PUBLIC ${MIKANTAP_IMGUI_DIR} ${MIKANTAP_IMGUI_DIR}/backends)
	# The demo window is left out of the copy.
	target_compile_definitions(mikantap_imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS)
	target_link_libraries(mikantap_imgui PUBLIC
		"-framework Carbon"
		"-framework Cocoa"
		"-framework GameController"
		"-framework Metal"
		"-framework QuartzCore"
	)

	# The bundle's icon, made from the branding folder's with the tools macOS carries
	set(MIKANTAP_BUNDLE_ICON ${CMAKE_CURRENT_BINARY_DIR}/MikanTap.icns)
	add_custom_command(OUTPUT ${MIKANTAP_BUNDLE_ICON}
		COMMAND sh ${PROJECT_SOURCE_DIR}/tools/macos_make_icon.sh ${MIKANTAP_BRANDING_ICON} ${MIKANTAP_BUNDLE_ICON}
		DEPENDS ${MIKANTAP_BRANDING_ICON} ${PROJECT_SOURCE_DIR}/tools/macos_make_icon.sh
		VERBATIM
	)
	set_source_files_properties(${MIKANTAP_BUNDLE_ICON} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)

	set(MIKANTAP_INFO_PLIST ${CMAKE_CURRENT_BINARY_DIR}/Info.plist)
	configure_file(Info.plist.in ${MIKANTAP_INFO_PLIST} @ONLY)

	# MikanTap.app. Its executable, Contents/MacOS/MikanTap, is also what runs
	# with --headless from a terminal.
	add_executable(MikanTap MACOSX_BUNDLE
		AppSettings.cpp
		CaptureStatus.cpp
		ClientProxy.cpp
		GeometryServer.cpp
		Headless.cpp
		SyphonCapture.mm
		SyphonSource.cpp
		TapFont.S
		TapPanels.cpp
		TapSession.cpp
		TapTheme.cpp
		TapWindowMac.mm
		main.cpp
		${MIKANTAP_BUNDLE_ICON}
	)

	mikantap_set_warnings(MikanTap)
	set_target_properties(MikanTap PROPERTIES MACOSX_BUNDLE_INFO_PLIST ${MIKANTAP_INFO_PLIST})
	set_source_files_properties(SyphonCapture.mm TapWindowMac.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
	# The font is compiled into the executable, so it is not copied into the bundle.
	set_source_files_properties(TapFont.S PROPERTIES
		COMPILE_DEFINITIONS "MIKANTAP_UI_FONT_PATH=\"${MIKANTAP_UI_FONT}\""
		OBJECT_DEPENDS "${MIKANTAP_UI_FONT}")
	target_compile_definitions(MikanTap PRIVATE MIKANTAP_VERSION="${PROJECT_VERSION}" MIKANTAP_HAS_WINDOW)
	target_link_libraries(MikanTap PRIVATE
		mikantap_codec
		mikantap_httplib
		mikantap_imgui
		mikantap_nlohmann_json
		mikantap_syphon
		mikantap_testpicture
	)
	return()
endif()

if(NOT WIN32)
	if(NOT TARGET PkgConfig::MIKANTAP_PIPEWIRE)
		message(WARNING "the MikanTap app is left out: libpipewire-0.3 was not found (libpipewire-0.3-dev has it)")
		return()
	endif()

	# The window is drawn through SDL2 and OpenGL. Without SDL2 the app is built
	# with no window, and runs with --headless.
	find_package(SDL2 QUIET)

	if(TARGET SDL2::SDL2)
		enable_language(ASM)

		add_library(mikantap_imgui STATIC
			${MIKANTAP_IMGUI_DIR}/imgui.cpp
			${MIKANTAP_IMGUI_DIR}/imgui_draw.cpp
			${MIKANTAP_IMGUI_DIR}/imgui_tables.cpp
			${MIKANTAP_IMGUI_DIR}/imgui_widgets.cpp
			${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
			${MIKANTAP_IMGUI_DIR}/backends/imgui_impl_sdl2.cpp
		)

		target_include_directories(mikantap_imgui SYSTEM PUBLIC ${MIKANTAP_IMGUI_DIR} ${MIKANTAP_IMGUI_DIR}/backends)
		# The demo window is left out of the copy.
		target_compile_definitions(mikantap_imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS)
		target_link_libraries(mikantap_imgui PUBLIC SDL2::SDL2 ${CMAKE_DL_LIBS})

		# The font is compiled into the executable, so it is not copied beside it.
		set(MIKANTAP_WINDOW_SOURCES TapFont.S TapPanels.cpp TapTheme.cpp TapWindowSdl.cpp)
		set_source_files_properties(TapFont.S PROPERTIES
			COMPILE_DEFINITIONS "MIKANTAP_UI_FONT_PATH=\"${MIKANTAP_UI_FONT}\""
			OBJECT_DEPENDS "${MIKANTAP_UI_FONT}")
	else()
		message(STATUS "MikanTap is built with no window: SDL2 was not found (libsdl2-dev has it)")
		set(MIKANTAP_WINDOW_SOURCES)
	endif()

	add_executable(MikanTap
		AppSettings.cpp
		CaptureStatus.cpp
		ClientProxy.cpp
		GeometryServer.cpp
		Headless.cpp
		PipeWireCapture.cpp
		PipeWireSource.cpp
		TapSession.cpp
		main.cpp
		${MIKANTAP_WINDOW_SOURCES}
	)

	mikantap_set_warnings(MikanTap)
	target_compile_definitions(MikanTap PRIVATE MIKANTAP_VERSION="${PROJECT_VERSION}")

	if(TARGET mikantap_imgui)
		target_compile_definitions(MikanTap PRIVATE MIKANTAP_HAS_WINDOW)
		target_link_libraries(MikanTap PRIVATE mikantap_imgui)
	endif()
	target_link_libraries(MikanTap PRIVATE
		mikantap_codec
		mikantap_httplib
		mikantap_nlohmann_json
		mikantap_testpicture
		PkgConfig::MIKANTAP_PIPEWIRE
	)
	return()
endif()

include(${PROJECT_SOURCE_DIR}/cmake/SpoutDX.cmake)

if(NOT TARGET mikantap_spoutdx)
	message(WARNING "the MikanTap app is left out: the Spout SDK is not under deps/Spout2-2.007h (SetupDeps_x64.bat fetches it)")
	return()
endif()

# Dear ImGui with its Win32 and Direct3D 11 backends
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

# The icon and the font are compiled into the executable through this resource
# script, so neither is copied beside it. The script also carries the version
# Explorer shows for the file.
set(MIKANTAP_RESOURCES_RC ${CMAKE_CURRENT_BINARY_DIR}/MikanTap.rc)
configure_file(MikanTap.rc.in ${MIKANTAP_RESOURCES_RC} @ONLY)
# The resource compiler does not report either file as an input of the script.
set_source_files_properties(${MIKANTAP_RESOURCES_RC} PROPERTIES
	OBJECT_DEPENDS "${MIKANTAP_BRANDING_ICON};${MIKANTAP_UI_FONT}")

add_executable(MikanTap
	AppSettings.cpp
	CaptureSource.cpp
	CaptureStatus.cpp
	ClientProxy.cpp
	GeometryServer.cpp
	Headless.cpp
	SpoutCapture.cpp
	TapSession.cpp
	TapPanels.cpp
	TapTheme.cpp
	TapWindowWin32.cpp
	main.cpp
	${MIKANTAP_RESOURCES_RC}
)

mikantap_set_warnings(MikanTap)
target_compile_definitions(MikanTap PRIVATE MIKANTAP_VERSION="${PROJECT_VERSION}" MIKANTAP_HAS_WINDOW)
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
