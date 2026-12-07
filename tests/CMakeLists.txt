# One plain executable for each group of tests, run by CTest. A test returns
# nonzero when a check fails. Libraries a test needs beyond the transport
# follow its name.
function(mikantap_add_test name)
	add_executable(${name} ${name}.cpp)
	mikantap_set_warnings(${name})
	target_link_libraries(${name} PRIVATE mikantap_transport ${ARGN})

	if(WIN32)
		# The prebuilt libdatachannel is a DLL, which has to sit beside the executable.
		add_custom_command(TARGET ${name} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E copy_if_different
				$<TARGET_FILE:LibDataChannel::LibDataChannel>
				$<TARGET_FILE_DIR:${name}>
		)
	endif()

	add_test(NAME ${name} COMMAND ${name})
	set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

mikantap_add_test(test_frame_tag)
mikantap_add_test(test_reorder_buffer)
mikantap_add_test(test_rate_controller)
mikantap_add_test(test_relay_frames)
mikantap_add_test(test_loopback)
mikantap_add_test(test_rgba_test_picture mikantap_testpicture)
# The app's messages to the editor, and the sequence it runs over them
mikantap_add_test(test_rpc_messages mikantap_app_rpc)
mikantap_add_test(test_rpc_client mikantap_app_rpc)

if(WIN32)
	mikantap_add_test(test_atlas mikantap_codec)
	# Runs Microsoft's software H.264 encoder and decoder, which Windows carries.
	mikantap_add_test(test_tap_video mikantap_codec mikantap_testpicture)
endif()
