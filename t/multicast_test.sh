#!/bin/sh
set -eu

TEST_BIN="$1"
HOST_BIN="$2"

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj '/CN=Vultitap multicast' \
    -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$scratch/host.key" -out "$scratch/host.crt" >/dev/null 2>&1

# run in-process 4-viewer native/mixed/fallback/rekey/lossy-observer suite
"$TEST_BIN" "$scratch/host.crt" "$scratch/host.key"

# verify host CLI multicast validation and stats command
if "$HOST_BIN" --listen-invites 45011 "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 127.0.0.1 --no-tui >/dev/null 2>&1; then
    echo "expected non-multicast address to be rejected" >&2
    exit 1
fi

if "$HOST_BIN" --listen-invites 45011 "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 232.42.42.19 --multicast-port 45011 \
    --no-tui >/dev/null 2>&1; then
    echo "expected colliding multicast port to be rejected" >&2
    exit 1
fi

stats_out=$(printf 'stats\nstop\n' | VULTITAP_BIND_ADDRESS=127.0.0.1 \
    "$HOST_BIN" --listen-invites 45021 "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 232.42.42.19 --multicast-port 45022 \
    --multicast-interface 127.0.0.1 --no-tui --select dual-pad)

printf '%s\n' "$stats_out" | grep -q '"multicast":true'
printf '%s\n' "$stats_out" | grep -q '"group":"232.42.42.19"'
printf '%s\n' "$stats_out" | grep -q '"port":45022'
echo "Host SSM CLI validation and stats command passed."
