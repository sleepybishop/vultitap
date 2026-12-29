#!/bin/sh
set -eu

# Never inherit a developer device profile or env overrides into a test host.
for v in $(env | sed -n 's/^\(VULTITAP_[^=]*\)=.*/\1/p'); do
    unset "$v"
done

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM
openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj '/CN=Vultitap loopback' \
    -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$scratch/peer.key" -out "$scratch/peer.crt" >/dev/null 2>&1
ln -s "$(realpath "$2")" "$scratch/partial"
"$1" "$scratch/peer.crt" "$scratch/peer.key" "$scratch/partial"
