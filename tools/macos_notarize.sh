#!/bin/sh
# Has Apple's notary service check a signed MikanTap.app, and any program named
# after it, then staples the ticket to the bundle so that it opens on a machine
# that is offline. A program on its own cannot carry a ticket, and macOS asks
# the service about it the first time it runs.
# usage: macos_notarize.sh <path to MikanTap.app> [program ...]
#
# The App Store Connect API key the service is asked with comes from the
# environment:
#   MIKANTAP_NOTARY_KEY        the path of the key's .p8 file
#   MIKANTAP_NOTARY_KEY_ID     the key's id
#   MIKANTAP_NOTARY_ISSUER_ID  the id of the team that issued it

set -eu

APP="$1"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

mkdir "$WORK/submit"

for item in "$@"; do
	ditto "$item" "$WORK/submit/$(basename "$item")"
done

ditto -c -k "$WORK/submit" "$WORK/submit.zip"
xcrun notarytool submit "$WORK/submit.zip" \
	--key "$MIKANTAP_NOTARY_KEY" --key-id "$MIKANTAP_NOTARY_KEY_ID" --issuer "$MIKANTAP_NOTARY_ISSUER_ID" \
	--wait
xcrun stapler staple "$APP"
