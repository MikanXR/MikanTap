# The sender the tap is tested with on macOS: a Syphon server that carries the
# test picture, or the three servers a Mikan client publishes. The part that
# publishes is a library, which the capture test uses too.
add_library(mikantap_patternsender STATIC PatternSender.mm)
mikantap_set_warnings(mikantap_patternsender)
set_source_files_properties(PatternSender.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
target_include_directories(mikantap_patternsender PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mikantap_patternsender PRIVATE mikantap_syphon)

add_executable(syphonpattern main.cpp)
mikantap_set_warnings(syphonpattern)
target_link_libraries(syphonpattern PRIVATE
	mikantap_patternsender mikantap_codec mikantap_testpicture "-framework CoreFoundation")
