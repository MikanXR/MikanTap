# The sender the tap is tested with on Linux: a PipeWire video node that carries
# the test picture, or the three nodes a Mikan client publishes. The part that
# publishes is a library, which the capture test uses too.
add_library(mikantap_patternsender STATIC PatternSender.cpp)
mikantap_set_warnings(mikantap_patternsender)
target_include_directories(mikantap_patternsender PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mikantap_patternsender PRIVATE PkgConfig::MIKANTAP_PIPEWIRE)

add_executable(pwpattern main.cpp)
mikantap_set_warnings(pwpattern)
target_link_libraries(pwpattern PRIVATE mikantap_patternsender mikantap_codec mikantap_testpicture)
