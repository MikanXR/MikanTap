cmake_minimum_required(VERSION 3.21)

project(MikanTap LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release)
endif()

# A project that only wants the libraries, such as the MikanXR editor plugin,
# turns the tools off.
option(MIKANTAP_BUILD_TOOLS "Build taptest and the other tools" ON)
option(MIKANTAP_BUILD_TESTS "Build the tests" ON)

include(cmake/LibDataChannel.cmake)

add_subdirectory(transport)

if(WIN32)
	add_subdirectory(codec)
endif()

if(MIKANTAP_BUILD_TOOLS)
	add_subdirectory(tools/taptest)
endif()

if(MIKANTAP_BUILD_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif()
