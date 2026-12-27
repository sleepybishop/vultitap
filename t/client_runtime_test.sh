#!/bin/sh
set -eu

# Never inherit a developer device profile into a test host.
unset VULTITAP_STATE_DIR

TEST_BIN="$1"

unset VULTITAP_CODECS VULTITAP_LOSS_TOLERANT VULTITAP_AUDIO_FEC \
      VULTITAP_VIDEO_PARITY VULTITAP_CC VULTITAP_ADAPT \
      VULTITAP_VIDEO_FPS VULTITAP_APP_THREAD

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj '/CN=Vultitap runtime' \
    -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$scratch/host.key" -out "$scratch/host.crt" >/dev/null 2>&1

"$TEST_BIN" "$scratch/host.crt" "$scratch/host.key"
