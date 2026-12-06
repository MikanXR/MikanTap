# The warning level of this project's own targets. Code that is not this
# project's, such as the Spout SDK, is left at its own.
function(mikantap_set_warnings target)
	if(MSVC)
		target_compile_options(${target} PRIVATE /W4)
		# The C runtime marks sscanf and fopen as deprecated in favor of
		# functions only it has. This code has to build elsewhere too.
		target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra)
	endif()
endfunction()
