"""Asks Cloudflare for short-lived ICE servers and writes them for taptest.

Reads the TURN key from the environment:
    TURN_KEY_ID          the key's id
    TURN_KEY_API_TOKEN   the key's API token

Writes one server per line, the format taptest's --ice-servers reads:
    stun <host> <port>
    turn <host> <port> <username> <credential>

Only TURN over UDP is kept, since that is the one relay transport taptest's ICE
backend speaks. The credential in the output file is short-lived, but it still
grants relay use until it expires, so the file stays out of git.
"""

import argparse
import json
import os
import sys
import urllib.error
import urllib.request
from urllib.parse import urlsplit

API_URL = "https://rtc.live.cloudflare.com/v1/turn/keys/{key_id}/credentials/generate-ice-servers"
TURN_UDP_PORTS = (3478, 443)


def parse_ice_url(url):
	"""Splits stun:host:port or turn:host:port?transport=udp into its parts."""
	scheme, _, rest = url.partition(":")
	address, _, query = rest.partition("?")
	host, _, port = address.rpartition(":")

	if not host:
		host, port = address, "3478"

	transport = "udp"

	for field in query.split("&"):
		name, _, value = field.partition("=")

		if name == "transport":
			transport = value

	return scheme, host, int(port), transport


def main():
	parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	parser.add_argument("--out", default="ice.txt", help="output file, default ice.txt")
	parser.add_argument("--ttl", type=int, default=86400, help="credential lifetime in seconds, default one day")
	args = parser.parse_args()

	key_id = os.environ.get("TURN_KEY_ID")
	token = os.environ.get("TURN_KEY_API_TOKEN")

	if not key_id or not token:
		sys.exit("Set TURN_KEY_ID and TURN_KEY_API_TOKEN first.")

	request = urllib.request.Request(
		API_URL.format(key_id=key_id),
		data=json.dumps({"ttl": args.ttl}).encode("utf-8"),
		headers={
			"Authorization": f"Bearer {token}",
			"Content-Type": "application/json",
			"User-Agent": "taptest-get-ice-servers",
		},
		method="POST",
	)

	try:
		with urllib.request.urlopen(request, timeout=20) as response:
			body = json.load(response)
	except urllib.error.HTTPError as error:
		sys.exit(f"Cloudflare answered HTTP {error.code}.")
	except urllib.error.URLError as error:
		sys.exit(f"Could not reach Cloudflare: {error.reason}")

	servers = body.get("iceServers", [])

	if isinstance(servers, dict):
		servers = [servers]

	lines = []
	has_stun = False
	turn_count = 0

	for server in servers:
		urls = server.get("urls", [])

		if isinstance(urls, str):
			urls = [urls]

		for url in urls:
			scheme, host, port, transport = parse_ice_url(url)

			if scheme == "stun" and not has_stun:
				lines.append(f"stun {host} {port}")
				has_stun = True
			elif scheme == "turn" and transport == "udp" and port in TURN_UDP_PORTS:
				lines.append(f"turn {host} {port} {server['username']} {server['credential']}")
				turn_count += 1

	if turn_count == 0:
		sys.exit("The response held no TURN over UDP server.")

	with open(args.out, "w", encoding="utf-8", newline="\n") as file:
		file.write("\n".join(lines) + "\n")

	print(f"Wrote {args.out}: {'1 STUN' if has_stun else 'no STUN'} and {turn_count} TURN server(s), valid {args.ttl} s.")


if __name__ == "__main__":
	main()
