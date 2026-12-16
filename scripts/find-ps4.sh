#!/usr/bin/env bash
# Print the IP of the PS4 running PS4 Cast, finding it if it moved.
#
# The console's DHCP lease drifts (it has been .4, .33, .117, .253 ...), and every
# script used to hard-code whichever address was current when it was written.
# Order: $PS4_IP if it answers -> last address that answered (.ps4cast-ip,
# gitignored) -> SSDP M-SEARCH (the app announces a UPnP MediaRenderer) -> a
# parallel scan of this Mac's /24 on :8080. A hit is cached for next time.
# Exit 1 (and print nothing) if no console answers.
set -uo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cache="$root/.ps4cast-ip"

is_ps4cast() {   # $1 = ip ; true if PS4 Cast's /status answers there
  curl -sS -m 2 "http://$1:8080/status" 2>/dev/null | grep -q '"ver"'
}
hit() { printf '%s\n' "$1" > "$cache" 2>/dev/null || true; printf '%s\n' "$1"; exit 0; }

[ -n "${PS4_IP:-}" ] && is_ps4cast "$PS4_IP" && hit "$PS4_IP"
[ -s "$cache" ] && { c="$(tr -d '[:space:]' < "$cache")"; [ -n "$c" ] && is_ps4cast "$c" && hit "$c"; }

# SSDP: ask MediaRenderers to identify themselves, then confirm each one.
for ip in $(python3 -I - <<'PY' 2>/dev/null
import socket, re, time
msg = ("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
       "MX: 1\r\nST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n").encode()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2); s.settimeout(0.4)
seen = set(); end = time.time() + 2.0
s.sendto(msg, ("239.255.255.250", 1900))
while time.time() < end:
    try: _, (a, _) = s.recvfrom(2048); seen.add(a)
    except socket.timeout: pass
print(" ".join(sorted(seen)))
PY
); do is_ps4cast "$ip" && hit "$ip"; done

# Last resort: scan this Mac's /24.
me="$(ipconfig getifaddr en0 2>/dev/null || ipconfig getifaddr en1 2>/dev/null || true)"
[ -n "$me" ] || exit 1
net="${me%.*}"
found="$(for i in $(seq 1 254); do ( nc -z -G 1 "$net.$i" 8080 2>/dev/null && echo "$net.$i" ) & done; wait)"
for ip in $found; do is_ps4cast "$ip" && hit "$ip"; done
exit 1
