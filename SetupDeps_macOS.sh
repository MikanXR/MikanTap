#!/bin/sh
# Builds the dependencies a macOS build keeps in deps/. It needs curl, and the
# compiler and perl that Xcode's command line tools carry. A dependency that is
# already there is left as it is, so running this again builds nothing. Delete
# its folder to have it built again.
#
#   deps/openssl    OpenSSL, as static libraries, for libdatachannel
#   deps/syphon     Syphon, as a static library, for reading and publishing
#                   the textures programs share
#
# A macOS build links no library of Homebrew's: one built there is built for
# the macOS it was built on, and a release has to run on the deployment target.
# So what is not a framework of the system is built here, for arm64 at that
# target. libdatachannel's own source is fetched by CMake when it configures.

set -eu

OPENSSL_VERSION=3.5.4
OPENSSL_SHA256=967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99
# A commit of Syphon's main branch, since its last tagged release has no Metal
# server. The one the MikanXR editor and client library are built with.
SYPHON_COMMIT=f4761677a45b8034a3c2069ec0f3d2553da81fba
DEPLOYMENT_TARGET=14.0
ARCH=arm64

cd "$(dirname "$0")"
ROOT_DIR="$(pwd)"
mkdir -p deps
DEPS_DIR="$(pwd)/deps"

if [ -f deps/openssl/lib/libssl.a ]; then
	echo "OpenSSL is already in deps/openssl, skipping"
else
	echo "Downloading OpenSSL $OPENSSL_VERSION..."
	rm -rf deps/openssl deps/openssl-src
	curl -f -L "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VERSION/openssl-$OPENSSL_VERSION.tar.gz" \
		--output deps/openssl.tar.gz
	echo "$OPENSSL_SHA256  deps/openssl.tar.gz" | shasum -a 256 --check
	mkdir deps/openssl-src
	tar -xzf deps/openssl.tar.gz -C deps/openssl-src --strip-components=1
	rm deps/openssl.tar.gz

	echo "Building OpenSSL..."
	# Static libraries only, and neither the programs nor the documents. The
	# folder OpenSSL would read certificates from is one no machine has, so
	# nothing a machine happens to hold there is ever trusted.
	(
		cd deps/openssl-src
		./Configure "darwin64-$ARCH-cc" no-shared no-tests no-apps no-docs \
			"-mmacosx-version-min=$DEPLOYMENT_TARGET" \
			--prefix="$DEPS_DIR/openssl-install" --openssldir=/nonexistent/mikantap-openssl > /dev/null
		make -j"$(sysctl -n hw.ncpu)" > /dev/null
		make install_sw > /dev/null
	)
	cp deps/openssl-src/LICENSE.txt deps/openssl-install/LICENSE.txt
	mv deps/openssl-install deps/openssl
	rm -rf deps/openssl-src
fi

if [ -f deps/syphon/lib/libSyphon.a ]; then
	echo "Syphon is already in deps/syphon, skipping"
else
	echo "Downloading Syphon $SYPHON_COMMIT..."
	rm -rf deps/syphon deps/syphon-src deps/syphon-build deps/syphon-install
	curl -f -L "https://github.com/Syphon/Syphon-Framework/archive/$SYPHON_COMMIT.tar.gz" --output deps/syphon.tar.gz
	mkdir -p deps/syphon-src deps/syphon-build deps/syphon-install/lib deps/syphon-install/include/Syphon
	tar -xzf deps/syphon.tar.gz -C deps/syphon-src --strip-components=1
	rm deps/syphon.tar.gz
	# The Metal server loads its shader from the framework bundle's compiled
	# library, which a static build has none of.
	patch -d deps/syphon-src -p1 < "$ROOT_DIR/tools/patches/syphon-metal-shader-from-source.patch"

	echo "Building Syphon..."
	# Syphon's sources name its headers as the framework's, under Syphon/.
	cp deps/syphon-src/*.h deps/syphon-install/include/Syphon/
	(
		cd deps/syphon-src
		for source in *.m; do
			clang -arch "$ARCH" "-mmacosx-version-min=$DEPLOYMENT_TARGET" -O2 -fvisibility=hidden \
				-DSYPHON_CORE_SHARE -DGL_SILENCE_DEPRECATION -Wno-deprecated-declarations -I. -I../syphon-install/include \
				-fobjc-arc -fobjc-weak -include Syphon_Prefix.pch -c "$source" -o "../syphon-build/$source.o"
		done
		for source in *.c; do
			clang -arch "$ARCH" "-mmacosx-version-min=$DEPLOYMENT_TARGET" -O2 -fvisibility=hidden \
				-DSYPHON_CORE_SHARE -DGL_SILENCE_DEPRECATION -Wno-deprecated-declarations -I. -I../syphon-install/include \
				-std=gnu99 -c "$source" -o "../syphon-build/$source.o"
		done
	)
	ar rcs deps/syphon-install/lib/libSyphon.a deps/syphon-build/*.o
	cp deps/syphon-src/License.txt deps/syphon-install/LICENSE.txt
	mv deps/syphon-install deps/syphon
	rm -rf deps/syphon-src deps/syphon-build
fi

echo "The dependencies are in deps/. Configure with: cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release"
