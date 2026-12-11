cmake_minimum_required(VERSION 3.21)

# A macOS build is for Apple silicon on macOS 14 or newer, as the MikanXR
# editor's is. Both are read by project(), so they are set ahead of it.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "The oldest macOS a build runs on")
set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "The processor a macOS build is for")

# The version a release is tagged with: v<VERSION>. tools/package.py reads it from this line.
project(MikanTap VERSION 0.4.0 LANGUAGES CXX)

if(APPLE)
	# Metal, Syphon and AppKit are reached from Objective-C++.
	enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The build type is the top project's to choose.
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release)
endif()

# A project that only wants the libraries, such as the MikanXR editor plugin,
# turns the tools and the tests off. One that takes this project in as a
# subdirectory gets neither unless it asks.
option(MIKANTAP_BUILD_TOOLS "Build taptest and the other tools" ${PROJECT_IS_TOP_LEVEL})
option(MIKANTAP_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(MIKANTAP_BUILD_APP "Build the MikanTap app" ${PROJECT_IS_TOP_LEVEL})

set(MIKANTAP_NVENC_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/deps/nvenc" CACHE PATH
	"The folder that holds nvEncodeAPI.h. Without the header the NVIDIA encoder builds to a stub.")

# The Tracy profiler client, for finding where a frame's time goes. A build
# that does not ask for it includes no Tracy header and links no Tracy code.
# The source is not part of this repository: MIKANTAP_TRACY_DIR is a Tracy
# source tree, such as the MikanXR checkout's thirdparty/tracy. A project that
# takes this one in and already has a TracyClient target, as the MikanXR editor
# does, has that one used. The client listens on this machine alone, on a port
# of its own, and collects nothing until a viewer connects.
option(MIKANTAP_TRACY "Build with the Tracy profiler client" OFF)
set(MIKANTAP_TRACY_DIR "" CACHE PATH "A Tracy source tree, for MIKANTAP_TRACY")
set(MIKANTAP_TRACY_PORT 8288)
# Everything that opens profiler zones links this. It is empty without MIKANTAP_TRACY.
add_library(mikantap_profiler INTERFACE)

if(MIKANTAP_TRACY)
	if(NOT TARGET TracyClient)
		if(NOT EXISTS "${MIKANTAP_TRACY_DIR}/public/TracyClient.cpp")
			message(FATAL_ERROR "MIKANTAP_TRACY is on and MIKANTAP_TRACY_DIR is not a Tracy source tree: '${MIKANTAP_TRACY_DIR}'")
		endif()

		set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
		set(TRACY_ON_DEMAND ON CACHE BOOL "" FORCE)
		set(TRACY_ONLY_LOCALHOST ON CACHE BOOL "" FORCE)
		set(TRACY_NO_BROADCAST ON CACHE BOOL "" FORCE)
		set(TRACY_NO_CRASH_HANDLER ON CACHE BOOL "" FORCE)
		add_subdirectory("${MIKANTAP_TRACY_DIR}" ${CMAKE_BINARY_DIR}/tracy EXCLUDE_FROM_ALL)
		target_compile_definitions(TracyClient PUBLIC TRACY_DATA_PORT=${MIKANTAP_TRACY_PORT})
		message(STATUS "Tracy profiler client: built in, port ${MIKANTAP_TRACY_PORT}")
	else()
		message(STATUS "Tracy profiler client: the one this build already has")
	endif()

	target_link_libraries(mikantap_profiler INTERFACE Tracy::TracyClient)
	target_compile_definitions(mikantap_profiler INTERFACE MIKANTAP_TRACY)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/cmake/LibDataChannel.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/Warnings.cmake)

add_subdirectory(transport)
add_subdirectory(codec)

# PipeWire, which is how programs on Linux share pictures. The app reads its
# senders through it and the test sender publishes through it.
if(UNIX AND NOT APPLE)
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(MIKANTAP_PIPEWIRE IMPORTED_TARGET GLOBAL libpipewire-0.3)
endif()

# The test picture, which only the tools, the app's capture check and the tests use
if(MIKANTAP_BUILD_TOOLS OR MIKANTAP_BUILD_TESTS OR MIKANTAP_BUILD_APP)
	add_subdirectory(testpicture)
endif()

if(APPLE)
	include(cmake/Syphon.cmake)
endif()

if(MIKANTAP_BUILD_TOOLS)
	add_subdirectory(tools/taptest)

	if(WIN32)
		add_subdirectory(tools/spoutpattern)
		add_subdirectory(tools/clientbench)
	elseif(TARGET mikantap_syphon)
		add_subdirectory(tools/syphonpattern)
	elseif(TARGET PkgConfig::MIKANTAP_PIPEWIRE)
		add_subdirectory(tools/pwpattern)
	endif()
endif()

if(MIKANTAP_BUILD_APP)
	add_subdirectory(app)
endif()

if(MIKANTAP_BUILD_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif()
