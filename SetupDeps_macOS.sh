#!/bin/sh
# Builds the dependencies a macOS build keeps in deps/. It needs curl, and the
# compiler and perl that Xcode's command line tools carry. A dependency that is
# already there is left as it is, so running this again builds nothing. Delete
# its folder to have it built again.
#
#   deps/openssl    OpenSSL, as static libraries, for libdatachannel
#
# A macOS build links no library of Homebrew's: one built there is built for
# the macOS it was built on, and a release has to run on the deployment target.
# So what is not a framework of the system is built here, for arm64 at that
# target. libdatachannel's own source is fetched by CMake when it configures.

set -eu

OPENSSL_VERSION=3.5.4
OPENSSL_SHA256=967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99
DEPLOYMENT_TARGET=14.0
ARCH=arm64

cd "$(dirname "$0")"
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

echo "The dependencies are in deps/. Configure with: cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release"
