#!/bin/sh
set -eu

host=$1
output=$(printf 'list\nselect missing\nlist\nselect keyboard-pointer\nlist\nstop\nselect dual-pad\n' |
    "$host" --select dual-pad 2>&1)
expected='running dual-pad (generation 1)
dual-pad (active)
keyboard-pointer
pattern-uds
keyboard-pointer-uds
quad-pad
unknown app: missing
dual-pad (active)
keyboard-pointer
pattern-uds
keyboard-pointer-uds
quad-pad
running keyboard-pointer (generation 2)
dual-pad
keyboard-pointer (active)
pattern-uds
keyboard-pointer-uds
quad-pad'

if [ "$output" != "$expected" ]; then
    printf 'Unexpected host output:\n%s\n' "$output" >&2
    exit 1
fi

if "$host" --select missing </dev/null >/dev/null 2>&1; then
    printf 'The host accepted an unknown startup app.\n' >&2
    exit 1
fi

help_out=$("$host" --help)
if [ "$help_out" != 'usage: vultitap-host [--select <id>]' ]; then
    printf 'Unexpected --help output: %s\n' "$help_out" >&2
    exit 1
fi

if "$host" --bogus </dev/null >/dev/null 2>&1; then
    printf 'The host accepted an unknown option.\n' >&2
    exit 1
fi

long_line=$(awk 'BEGIN { for (i = 0; i < 300; i++) printf "a"; printf "\n" }')
idle_out=$(printf 'list\n%s\nselect dual-pad\nlist\nstop\n' "$long_line" | "$host" 2>&1)
idle_expected='dual-pad
keyboard-pointer
pattern-uds
keyboard-pointer-uds
quad-pad
invalid command line
running dual-pad (generation 1)
dual-pad (active)
keyboard-pointer
pattern-uds
keyboard-pointer-uds
quad-pad'

if [ "$idle_out" != "$idle_expected" ]; then
    printf 'Unexpected idle host output:\n%s\n' "$idle_out" >&2
    exit 1
fi
uds_out=$(printf 'select pattern-uds\nselect keyboard-pointer-uds\nselect dual-pad\nstop\n' | "$host")
uds_expected='running pattern-uds (generation 1)
running keyboard-pointer-uds (generation 2)
running dual-pad (generation 3)'
if [ "$uds_out" != "$uds_expected" ]; then
    printf 'Unexpected UDS host output:\n%s\n' "$uds_out" >&2
    exit 1
fi
printf 'Local host CLI passed.\n'
