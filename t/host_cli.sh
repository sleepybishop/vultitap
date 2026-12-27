#!/bin/sh
set -eu

# Never inherit a developer device profile into a test host.
unset VULTITAP_STATE_DIR

host=$1
output=$(printf 'list\nselect missing\nlist\nselect quad-pad\nlist\nstop\nselect dual-pad\n' |
    "$host" --select dual-pad 2>&1)
expected='running dual-pad (generation 1)
dual-pad (active)
quad-pad
unknown app: missing
dual-pad (active)
quad-pad
running quad-pad (generation 2)
dual-pad
quad-pad (active)'

if [ "$output" != "$expected" ]; then
    printf 'Unexpected host output:\n%s\n' "$output" >&2
    exit 1
fi

if "$host" --select missing </dev/null >/dev/null 2>&1; then
    printf 'The host accepted an unknown startup app.\n' >&2
    exit 1
fi

help_out=$("$host" --help)
case "$help_out" in
'usage: vultitap-host-qlinq ['*'--select <id>]') ;;
*)
    printf 'Unexpected --help output: %s\n' "$help_out" >&2
    exit 1
    ;;
esac

if "$host" --bogus </dev/null >/dev/null 2>&1; then
    printf 'The host accepted an unknown option.\n' >&2
    exit 1
fi

long_line=$(awk 'BEGIN { for (i = 0; i < 600; i++) printf "a"; printf "\n" }')
idle_out=$(printf 'list\n%s\nselect dual-pad\nlist\nstop\n' "$long_line" | "$host" 2>&1)
idle_expected='dual-pad
quad-pad
invalid command line
running dual-pad (generation 1)
dual-pad (active)
quad-pad'

if [ "$idle_out" != "$idle_expected" ]; then
    printf 'Unexpected idle host output:\n%s\n' "$idle_out" >&2
    exit 1
fi
switch_out=$(printf 'select quad-pad\nselect dual-pad\nstop\n' | "$host")
switch_expected='running quad-pad (generation 1)
running dual-pad (generation 2)'
if [ "$switch_out" != "$switch_expected" ]; then
    printf 'Unexpected switch host output:\n%s\n' "$switch_out" >&2
    exit 1
fi
printf 'Local host CLI passed.\n'
