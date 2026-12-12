# Provides the LibDataChannel::LibDataChannel target.
#
# A project that already has the target keeps its own. Otherwise Windows uses the
# prebuilt MSVC package, which carries its TLS library inside the DLL: the one at
# MIKANTAP_LIBDATACHANNEL_DIR when that is set, else the one unpacked under
# deps/libdatachannel. Other platforms build the same tag from source: Linux
# against the system OpenSSL, and macOS against the static OpenSSL that
# SetupDeps_macOS.sh builds under deps/openssl, since macOS has none of its own
# and a release links no library of Homebrew's.

set(MIKANTAP_LIBDATACHANNEL_TAG v0.25.0)

set(MIKANTAP_LIBDATACHANNEL_DIR "" CACHE PATH
	"The lib/cmake/LibDataChannel folder of a libdatachannel package, in place of the one under deps/")

# What links libdatachannel names it by this. On macOS it is the static
# library, so neither the app bundle nor a tool has a library to carry. It is
# set ahead of the return below, since a project that brings its own target
# still has these libraries link it.
if(APPLE)
	set(MIKANTAP_LIBDATACHANNEL_TARGET LibDataChannel::LibDataChannelStatic)
else()
	set(MIKANTAP_LIBDATACHANNEL_TARGET LibDataChannel::LibDataChannel)
endif()

if(TARGET LibDataChannel::LibDataChannel)
	return()
endif()

if(WIN32)
	if(MIKANTAP_LIBDATACHANNEL_DIR)
		set(LibDataChannel_DIR "${MIKANTAP_LIBDATACHANNEL_DIR}")
	else()
		file(GLOB _ldc_config_dirs
			"${PROJECT_SOURCE_DIR}/deps/libdatachannel/*/lib/cmake/LibDataChannel")

		if(NOT _ldc_config_dirs)
			message(FATAL_ERROR
				"Unpack libdatachannel-${MIKANTAP_LIBDATACHANNEL_TAG}-windows-x64.zip into "
				"${PROJECT_SOURCE_DIR}/deps/libdatachannel (SetupDeps_x64.bat does), "
				"or set MIKANTAP_LIBDATACHANNEL_DIR")
		endif()

		list(GET _ldc_config_dirs 0 LibDataChannel_DIR)
	endif()

	# The package ships a Release build only. Its DLL takes and returns standard
	# library types, which the debug C++ runtime lays out another way: a Debug
	# build against it reads an address as empty and fails where the two meet.
	# So every configuration uses the release runtime, and Debug stays unoptimized
	# with its symbols. A project that takes this one in chooses its own runtime.
	if(PROJECT_IS_TOP_LEVEL)
		set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
	endif()

	# The package ships no other configuration.
	set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG Release)
	set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
	set(CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL Release)

	find_package(LibDataChannel REQUIRED CONFIG)

	# The libraries name the target in what they pass on to whoever links them,
	# so a project that takes this one in as a subdirectory has to see it too.
	set_target_properties(LibDataChannel::LibDataChannel PROPERTIES IMPORTED_GLOBAL TRUE)
else()
	include(FetchContent)

	if(APPLE)
		set(MIKANTAP_OPENSSL_DIR "${PROJECT_SOURCE_DIR}/deps/openssl" CACHE PATH
			"The folder of a static OpenSSL built for the deployment target")

		if(NOT EXISTS "${MIKANTAP_OPENSSL_DIR}/lib/libssl.a")
			message(FATAL_ERROR
				"OpenSSL was not found in ${MIKANTAP_OPENSSL_DIR} (SetupDeps_macOS.sh builds it), "
				"or set MIKANTAP_OPENSSL_DIR")
		endif()

		# Only this OpenSSL: a copy Homebrew installed is never found in its place.
		set(OPENSSL_ROOT_DIR "${MIKANTAP_OPENSSL_DIR}" CACHE PATH "" FORCE)
		set(OPENSSL_USE_STATIC_LIBS TRUE)
	endif()

	set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
	set(NO_TESTS ON CACHE BOOL "" FORCE)

	# Only what these libraries link is built, and nothing of libdatachannel's is
	# installed: a project that takes this one in would otherwise find
	# libdatachannel's headers and libraries in its own install. A CMake older than
	# 3.28 has no word for that and builds and installs all of it.
	set(_ldc_exclude "")

	if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
		set(_ldc_exclude EXCLUDE_FROM_ALL)
	endif()

	FetchContent_Declare(libdatachannel
		GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
		GIT_TAG ${MIKANTAP_LIBDATACHANNEL_TAG}
		GIT_SUBMODULES_RECURSE ON
		${_ldc_exclude}
	)
	FetchContent_MakeAvailable(libdatachannel)
endif()
