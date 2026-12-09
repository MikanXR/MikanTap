cmake_minimum_required(VERSION 3.21)

# The version a release is tagged with: v<VERSION>. tools/package.py reads it from this line.
project(MikanTap VERSION 0.3.0 LANGUAGES CXX)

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

include(${CMAKE_CURRENT_LIST_DIR}/cmake/LibDataChannel.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/Warnings.cmake)

add_subdirectory(transport)
add_subdirectory(codec)

# PipeWire, which is how programs on Linux share pictures. The app reads its
# senders through it and the test sender publishes through it.
if(NOT WIN32)
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(MIKANTAP_PIPEWIRE IMPORTED_TARGET GLOBAL libpipewire-0.3)
endif()

# The test picture, which only the tools, the app's capture check and the tests use
if(MIKANTAP_BUILD_TOOLS OR MIKANTAP_BUILD_TESTS OR MIKANTAP_BUILD_APP)
	add_subdirectory(testpicture)
endif()

if(MIKANTAP_BUILD_TOOLS)
	add_subdirectory(tools/taptest)

	if(WIN32)
		add_subdirectory(tools/spoutpattern)
		add_subdirectory(tools/clientbench)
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
