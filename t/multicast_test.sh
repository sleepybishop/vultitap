#!/bin/sh
set -eu

# Never inherit a developer device profile into a test host.
unset VULTITAP_STATE_DIR

TEST_BIN="$1"
HOST_BIN="$2"

unset VULTITAP_MULTICAST_GROUP VULTITAP_MULTICAST_PORT \
      VULTITAP_MULTICAST_INTERFACE VULTITAP_CODECS \
      VULTITAP_VIDEO_FPS VULTITAP_LOSS_TOLERANT VULTITAP_APP_THREAD

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj '/CN=Vultitap multicast' \
    -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$scratch/host.key" -out "$scratch/host.crt" >/dev/null 2>&1

# run in-process 4-viewer native/mixed/fallback/rekey/lossy-observer/switch suite
"$TEST_BIN" "$scratch/host.crt" "$scratch/host.key"

# allocate two distinct ephemeral UDP ports for CLI checks
ports=$(python3 -c '
import socket
def get_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
p1 = get_port()
p2 = get_port()
while p2 == p1:
    p2 = get_port()
print(p1, p2)
')
set -- $ports
PORT1="$1"
PORT2="$2"

expect_fail() {
    expected="$1"
    shift
    err_file="$scratch/err.txt"
    if VULTITAP_BIND_ADDRESS=127.0.0.1 "$@" >/dev/null 2>"$err_file"; then
        echo "expected failure ($expected) for: $*" >&2
        exit 1
    fi
    if ! grep -Fq "$expected" "$err_file"; then
        echo "unexpected error for $* (wanted '$expected'):" >&2
        cat "$err_file" >&2
        exit 1
    fi
}

# verify strict SSM, port, interface, and IP-version validation
expect_fail "invalid SSM multicast group address" \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 127.0.0.1 --no-tui

expect_fail "invalid SSM multicast group address" \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 239.1.2.3 --no-tui

expect_fail "multicast port must differ from the listener port" \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 232.42.42.19 --multicast-port "$PORT1" \
    --no-tui

expect_fail "same IP version" \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group ff32::8000:19 --multicast-port "$PORT2" \
    --no-tui

expect_fail "invalid multicast interface address" \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 232.42.42.19 --multicast-port "$PORT2" \
    --multicast-interface 0.0.0.0 --no-tui

stats_out=$(printf 'stats\nstop\n' | VULTITAP_BIND_ADDRESS=127.0.0.1 \
    "$HOST_BIN" --listen-invites "$PORT1" "$scratch/host.crt" "$scratch/host.key" \
    "$scratch/host.crt" --multicast-group 232.42.42.19 --multicast-port "$PORT2" \
    --multicast-interface 127.0.0.1 --no-tui --select dual-pad)

printf '%s\n' "$stats_out" | grep -q '"multicast":true'
printf '%s\n' "$stats_out" | grep -q '"group":"232.42.42.19"'
printf '%s\n' "$stats_out" | grep -q "\"port\":$PORT2"
echo "Host SSM CLI validation and stats command passed."
