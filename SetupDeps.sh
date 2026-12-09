#!/bin/sh
# Downloads the one dependency a Linux build keeps in deps/ and nothing else. It
# needs curl. A dependency that is already there is left as it is, so running
# this again downloads nothing. Delete the file to have it fetched again.
#
#   deps/nvenc/nvEncodeAPI.h    NVIDIA's encoder API header
#
# Without the header the NVIDIA encoder builds to a stub, and the build is
# otherwise the same. Everything else a Linux build needs comes from the
# system's packages, which the README lists, and from libdatachannel's source,
# which CMake fetches when it configures.

set -eu

NVCODEC_HEADERS_TAG=n13.0.19.0

cd "$(dirname "$0")"
mkdir -p deps/nvenc

if [ -f deps/nvenc/nvEncodeAPI.h ]; then
	echo "nvEncodeAPI.h is already in deps/nvenc, skipping"
else
	echo "Downloading nvEncodeAPI.h $NVCODEC_HEADERS_TAG..."
	curl -f -L "https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/$NVCODEC_HEADERS_TAG/include/ffnvcodec/nvEncodeAPI.h" \
		--output deps/nvenc/nvEncodeAPI.h.part
	mv deps/nvenc/nvEncodeAPI.h.part deps/nvenc/nvEncodeAPI.h
fi

echo "The dependencies are in deps/. Configure with: cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release"
