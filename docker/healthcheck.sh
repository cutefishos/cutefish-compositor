#!/bin/bash
set -euo pipefail
pgrep -f '^/usr/bin/cutefish-compositor ' >/dev/null
pgrep -f '/lsiopy/bin/selkies --addr=' >/dev/null
test -S /config/.XDG/cutefish-0
curl --fail --silent --insecure https://127.0.0.1:3001/ -o /dev/null
