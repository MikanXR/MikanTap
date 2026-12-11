# Syphon, which programs on macOS share textures through. SetupDeps_macOS.sh
# builds it as a static library under deps/. Defines mikantap_syphon when it is
# there.
set(MIKANTAP_SYPHON_DIR "${PROJECT_SOURCE_DIR}/deps/syphon" CACHE PATH "Folder holding Syphon's lib and include folders")

if(EXISTS "${MIKANTAP_SYPHON_DIR}/lib/libSyphon.a" AND NOT TARGET mikantap_syphon)
	add_library(mikantap_syphon STATIC IMPORTED GLOBAL)
	set_target_properties(mikantap_syphon PROPERTIES
		IMPORTED_LOCATION "${MIKANTAP_SYPHON_DIR}/lib/libSyphon.a"
		INTERFACE_INCLUDE_DIRECTORIES "${MIKANTAP_SYPHON_DIR}/include"
	)
	# A static library carries no word of the frameworks it uses.
	target_link_libraries(mikantap_syphon INTERFACE
		"-framework Cocoa"
		"-framework IOSurface"
		"-framework Metal"
		"-framework OpenGL"
		"-framework QuartzCore"
	)
endif()
