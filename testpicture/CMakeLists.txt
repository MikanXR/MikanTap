# The RGBA test picture the tools send and the tests check. Portable, and built
# only when a tool, the app's capture check or a test asks for it.
add_library(mikantap_testpicture STATIC
	RgbaTestPicture.cpp
)

mikantap_set_warnings(mikantap_testpicture)
target_include_directories(mikantap_testpicture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
