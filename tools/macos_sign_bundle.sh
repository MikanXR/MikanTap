#!/bin/sh
# Signs MikanTap.app, and any program named after it, on macOS.
# usage: macos_sign_bundle.sh <path to MikanTap.app> [program ...]
#
# The signature is ad hoc unless MIKANTAP_CODESIGN_IDENTITY names a signing
# identity in the keychain. Apple silicon runs no unsigned code, and an ad hoc
# signature is enough to run on the machine that built it. A release signs
# with a Developer ID Application identity, with the hardened runtime and a
# timestamp, which is what Apple's notary service asks for. The bundle carries
# no library and no helper, so there is nothing inside it to sign first.

set -eu

IDENTITY="${MIKANTAP_CODESIGN_IDENTITY:--}"

for item in "$@"; do
	# codesign refuses to sign over extended attributes.
	xattr -cr "$item"

	if [ "$IDENTITY" = "-" ]; then
		codesign --force --sign - "$item"
	else
		codesign --force --options runtime --timestamp --sign "$IDENTITY" "$item"
	fi

	codesign --verify --strict "$item"
done
