# Provides the LibDataChannel::LibDataChannel target.
#
# Windows uses the project's prebuilt MSVC package unpacked under deps/libdatachannel,
# which carries its TLS library inside the DLL. Other platforms build the same tag
# from source against the system OpenSSL.

set(MIKANTAP_LIBDATACHANNEL_TAG v0.25.0)

if(WIN32)
	file(GLOB _ldc_config_dirs
		"${CMAKE_SOURCE_DIR}/deps/libdatachannel/*/lib/cmake/LibDataChannel")

	if(NOT _ldc_config_dirs)
		message(FATAL_ERROR
			"Unpack libdatachannel-${MIKANTAP_LIBDATACHANNEL_TAG}-windows-x64.zip into deps/libdatachannel")
	endif()

	list(GET _ldc_config_dirs 0 LibDataChannel_DIR)

	# The package ships a Release build only.
	set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG Release)
	set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
	set(CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL Release)

	find_package(LibDataChannel REQUIRED CONFIG)
else()
	include(FetchContent)

	set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
	set(NO_TESTS ON CACHE BOOL "" FORCE)

	FetchContent_Declare(libdatachannel
		GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
		GIT_TAG ${MIKANTAP_LIBDATACHANNEL_TAG}
		GIT_SUBMODULES_RECURSE ON
	)
	FetchContent_MakeAvailable(libdatachannel)
endif()
